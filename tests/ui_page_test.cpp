// The real page (qrc:/ui/index.html) with a real RpcClient against a stand-in
// daemon.  No network, no live daemon: HOME and every XDG directory point into a
// temporary directory.
#include "rpc_client.h"

#include <QApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLocalServer>
#include <QLocalSocket>
#include <QNetworkProxy>
#include <QPointer>
#include <QTemporaryDir>
#include <QWebChannel>
#include <QWebEnginePage>
#include <QWebEngineView>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <unistd.h>

#define REQUIRE(cond)                                                        \
  do {                                                                       \
    if (!(cond)) {                                                           \
      std::fprintf(stderr, "%s:%d: failed: %s\n", __FILE__, __LINE__, #cond); \
      std::exit(1);                                                          \
    }                                                                        \
  } while (0)

static const QString evil =
    QStringLiteral("<img src=x onerror=\"window.pwned=1\"><b>Bad</b> & \"title\"");

// Answers like altpaperd; `full` adds the methods and keys of the UI contract.
class FakeDaemon : public QLocalServer {
 public:
  bool full = false;
  bool holdApply = false;       // never answer wallpaper.apply
  bool rejectSettings = false;  // fail settings.set
  QList<QJsonObject> calls;
  QString playing;  // wallpaper on FAKE-1
  QString root;     // of steam:1
  QString crash;    // the renderer gives up with this error
  QString refuse;   // wallpaper.apply fails with this error
  QString pause;    // pauseReason of the renderer row
  QString framePath = "dmabuf";
  QString rowOutput = "FAKE-1";  // "*" is what clone and span report
  bool useItems = false;  // answer catalog.list with `items` instead of the built-in catalog
  QJsonArray items;
  QJsonArray outputs{QJsonObject{{"name", "FAKE-1"},
                                 {"geometry", QJsonObject{{"x", 0}, {"y", 0}, {"width", 2560}, {"height", 1440}}},
                                 {"bufferScale", 1}}};
  QPointer<QLocalSocket> peer;

  void notify(const char *method) {
    peer->write(QJsonDocument(QJsonObject{{"jsonrpc", "2.0"}, {"method", method}}).toJson(QJsonDocument::Compact) + '\n');
  }

  FakeDaemon() {
    connect(this, &QLocalServer::newConnection, [this] {
      peer = nextPendingConnection();
      QLocalSocket *socket = peer;
      connect(socket, &QLocalSocket::readyRead, socket, [this, socket] {
        while (socket->canReadLine()) answer(socket, QJsonDocument::fromJson(socket->readLine()).object());
      });
    });
  }

  QList<QJsonObject> paramsOf(const QString &method) const {
    QList<QJsonObject> out;
    for (const auto &call : calls)
      if (call.value("method").toString() == method) out << call.value("params").toObject();
    return out;
  }

 private:
  QJsonObject settings() const {
    QJsonObject s{{"fpsCap", 60},         {"defaultVolume", 0.8},       {"gamingMode", "auto"},
                  {"gamingBlacklist", QJsonArray{}}, {"customFolders", QJsonArray{}},
                  {"favorites", QJsonArray{}}};
    if (full)
      for (const char *key : {"muted", "paused", "pauseOnFullscreen", "pauseOnMaximized"})
        s.insert(key, false);
    return s;
  }

  QJsonArray catalog() const {
    if (useItems) return items;
    const QJsonObject properties{
        {"shadow", QJsonObject{{"type", "bool"}, {"text", "<font color=red>Shadow"}, {"value", false}, {"order", 1}}},
        {"tint", QJsonObject{{"type", "color"}, {"text", "Tint"}, {"value", "0 0 0"}, {"order", 2},
                             {"condition", "shadow.value == 1"}}},
        {"word", QJsonObject{{"type", "textinput"}, {"text", "<img src=x onerror=\"window.pwned=2\">Word"},
                             {"value", ""}, {"order", 3}}},
        {"size", QJsonObject{{"type", "slider"}, {"text", "Size"}, {"value", 1}, {"min", 0}, {"max", 10},
                             {"order", 4}}},
        // As the daemon adds it to every moving wallpaper.
        {"speed", QJsonObject{{"type", "slider"}, {"text", "Speed"}, {"value", 1}, {"min", 0.1}, {"max", 4},
                              {"step", 0.1}, {"builtin", true}}}};
    return {QJsonObject{{"id", "steam:1"}, {"title", evil}, {"type", "scene"}, {"root", root},
                        {"tags", QJsonArray{"<i>tag</i>"}}, {"properties", properties}},
            QJsonObject{{"id", "steam:2"}, {"title", "Calm water"}, {"type", "video"},
                        {"properties", QJsonObject{}}},
            QJsonObject{{"id", "steam:3"}, {"title", "Lonely preset"}, {"type", "preset"},
                        {"dependency", "99"}, {"missingDependency", true}}};
  }

  void answer(QLocalSocket *socket, const QJsonObject &call) {
    calls << call;
    const QString method = call.value("method").toString();
    const QJsonObject params = call.value("params").toObject();
    QJsonObject reply{{"jsonrpc", "2.0"}, {"id", call.value("id")}};
    QJsonValue result = QJsonObject{};
    if (method == "wallpaper.apply" && holdApply) return;
    if (method == "settings.set" && rejectSettings)
      reply.insert("error", QJsonObject{{"code", -32000}, {"message", "settings write failed"}});
    if (method == "catalog.list") {
      result = catalog();
    } else if (method == "monitor.list") {
      result = outputs;
    } else if (method == "settings.get" || method == "settings.set") {
      QJsonObject s = settings();
      for (auto it = params.begin(); it != params.end(); ++it) s.insert(it.key(), it.value());
      result = s;
    } else if (method == "status.get") {
      QJsonArray renderers;
      if (!playing.isEmpty()) {
        QJsonObject row{{"output", rowOutput}, {"wallpaperId", playing}, {"fps", 60.0}, {"state", "running"}};
        if (full) row.insert("framePath", framePath);
        if (!pause.isEmpty()) {
          row.insert("paused", true);
          row.insert("pauseReason", pause);
        }
        if (!crash.isEmpty()) {
          row.insert("state", "safe-mode");
          row.insert("safeMode", true);
          row.insert("error", crash);
        }
        renderers.append(row);
      }
      result = QJsonObject{{"renderers", renderers}, {"catalog", QJsonObject{{"items", 2}}}};
    } else if (method == "wallpaper.apply" && !refuse.isEmpty()) {
      reply.insert("error", QJsonObject{{"code", -32001}, {"message", refuse}});
    } else if (method == "wallpaper.apply") {
      playing = params.value("id").toString();
    } else if (method == "wallpaper.stop") {
      playing.clear();
    } else if ((method == "layout.get" || method == "layout.set") && full) {
      QJsonArray layoutOutputs;
      for (const auto &o : outputs) {
        const QJsonObject g = o.toObject().value("geometry").toObject();
        layoutOutputs.append(QJsonObject{{"name", o.toObject().value("name")}, {"x", g.value("x")}, {"y", g.value("y")},
                                         {"width", g.value("width")}, {"height", g.value("height")}, {"scale", 1}});
      }
      result = QJsonObject{{"mode", "separate"}, {"outputs", layoutOutputs},
                           {"placement", params.value("placement").toObject()}};
    } else if (method == "layout.get" || method == "layout.set") {
      reply.insert("error", QJsonObject{{"code", -32601}, {"message", "method not found"}});
    }
    if (!reply.contains("error")) reply.insert("result", result);
    socket->write(QJsonDocument(reply).toJson(QJsonDocument::Compact) + '\n');
  }
};

static bool waitFor(const std::function<bool()> &done, int ms = 20000) {
  QElapsedTimer timer;
  timer.start();
  while (!done()) {
    if (timer.elapsed() > ms) return false;
    QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
  }
  return true;
}

static QWebEnginePage *page = nullptr;

// CPU time the page's renderer process has used.  Limits on wall time fail
// when other suites keep every core busy; this counts only the page's own work.
static qint64 rendererCpuMs() {
  QFile stat(QStringLiteral("/proc/%1/stat").arg(page->renderProcessPid()));
  REQUIRE(stat.open(QIODevice::ReadOnly));
  // utime and stime are fields 14 and 15; the name in field 2 may hold spaces.
  const QByteArray line = stat.readAll();
  const QList<QByteArray> fields = line.mid(line.lastIndexOf(')') + 2).split(' ');
  return (fields[11].toLongLong() + fields[12].toLongLong()) * 1000 / sysconf(_SC_CLK_TCK);
}

static QVariant js(const QString &code) {
  QVariant out;
  bool done = false;
  page->runJavaScript(code, [&](const QVariant &value) {
    out = value;
    done = true;
  });
  REQUIRE(waitFor([&] { return done; }));
  return out;
}

// Waits for the page to reach a state; prints it if it never does.
#define PAGE(expr)                                                            \
  do {                                                                        \
    if (!waitFor([&] { return js(QStringLiteral(expr)).toBool(); })) {        \
      std::fprintf(stderr, "%s:%d: page never reached: %s\n", __FILE__, __LINE__, expr); \
      std::exit(1);                                                           \
    }                                                                         \
  } while (0)

static void click(const char *selector) {
  js(QStringLiteral("document.querySelector('%1').click()").arg(QString::fromUtf8(selector)));
}

#include "fake_steam.h"

static void write(const QString &path, const QByteArray &data) {
  QDir().mkpath(QFileInfo(path).path());
  QFile file(path);
  REQUIRE(file.open(QIODevice::WriteOnly));
  file.write(data);
}

int main(int argc, char **argv) {
  QTemporaryDir home;
  REQUIRE(home.isValid());
  qputenv("HOME", home.path().toUtf8());
  for (const char *name : {"XDG_RUNTIME_DIR", "XDG_DATA_HOME", "XDG_CACHE_HOME", "XDG_CONFIG_HOME"}) {
    const QString dir = home.filePath(QString::fromLatin1(name));
    QDir().mkpath(dir);
    QFile::setPermissions(dir, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner);
    qputenv(name, dir.toUtf8());
  }
  qputenv("QT_QPA_PLATFORM", "offscreen");
  // Offscreen Chromium still opens the desktop's display for GPU work and traps.
  qunsetenv("DISPLAY");
  qunsetenv("WAYLAND_DISPLAY");
  qputenv("QTWEBENGINE_DISABLE_SANDBOX", "1");
  // Offscreen needs no GPU; Chromium's GPU thread traps on some desktops without this.
  if (qEnvironmentVariableIsEmpty("QTWEBENGINE_CHROMIUM_FLAGS")) qputenv("QTWEBENGINE_CHROMIUM_FLAGS", "--disable-gpu");
  QApplication app(argc, argv);
  // Workshop is the stand-in; everything else is refused by it, so no network.
  FakeSteam steam;
  startFakeSteam(steam, home.path());
  steam.respond = [](const QByteArray &) {
    return http(200, browsePage(QJsonArray{QJsonObject{{"publishedfileid", "42"}, {"title", "Remote"}}}, 1));
  };

  // A stand-in DepotDownloader: shows a code, then lets it expire when told.
  // Approved, it fails only when told: a loaded machine may look less often.
  const QString expire = home.filePath(QStringLiteral("expire"));
  const QString depot = QString::fromUtf8(qgetenv("XDG_DATA_HOME")) + "/altpaper/depotdownloader/DepotDownloader";
  const QString approve = home.filePath(QStringLiteral("approve"));
  const QString fail = home.filePath(QStringLiteral("fail"));
  write(depot, QStringLiteral("#!/bin/sh\ncat %1/steam_qr_1.txt\n"
                              "while [ ! -f %2 ] && [ ! -f %3 ]; do sleep 0.1; done\n"
                              "[ -f %3 ] && { echo 'Got 12 licenses for account!';"
                              " while [ ! -f %4 ]; do sleep 0.1; done; }\nexit 1\n")
                   .arg(QStringLiteral(DATA_DIR), expire, approve, fail).toUtf8());
  QFile::setPermissions(depot, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner);
  // A Steam client that looks logged on, so a failed login falls back to waiting
  // for it.  Everything that fallback could start is a stub: no real Steam.
  write(home.filePath(QStringLiteral(".local/share/Steam/logs/connection_log.txt")), "[Logged On]\n");
  for (const char *tool : {"python3", "xdg-open", "steam"}) {
    const QString stub = home.filePath(QStringLiteral("bin/") + QLatin1String(tool));
    write(stub, "#!/bin/sh\nexec sleep 30\n");
    QFile::setPermissions(stub, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner);
  }
  const QByteArray path = qgetenv("PATH");
  qputenv("PATH", home.filePath(QStringLiteral("bin")).toUtf8() + ':' + path);
  write(QString::fromUtf8(qgetenv("XDG_DATA_HOME")) + "/altpaper/steam-ugc/workshop-download.py", "");
  QProcess fakeSteamClient;
  fakeSteamClient.start("bash", {"-c", "exec -a /usr/bin/steam sleep 120"});
  REQUIRE(fakeSteamClient.waitForStarted());

  FakeDaemon daemon;
  daemon.root = home.filePath(QStringLiteral("item1"));
  QDir().mkpath(daemon.root);
  {
    QFile project(daemon.root + "/project.json");
    REQUIRE(project.open(QIODevice::WriteOnly));
    project.write(R"({"general":{"properties":{"shadow":{"value":false},"tint":{"value":"0 0 0"},"word":{"value":""},"size":{"value":1}}}})");
  }
  const QString socket = QString::fromUtf8(qgetenv("XDG_RUNTIME_DIR")) + "/altpaper.sock";
  REQUIRE(daemon.listen(socket));

  RpcClient client;
  QWebEngineView view;
  page = view.page();
  QWebChannel channel;
  channel.registerObject(QStringLiteral("client"), &client);
  page->setWebChannel(&channel);
  view.resize(1320, 860);
  view.show();
  view.load(QUrl(QStringLiteral("qrc:/ui/index.html")));

  // A title with HTML shows up as text, everywhere it appears.
  PAGE("document.querySelectorAll('#libGrid .card').length === 3");
  // Any script error from here on fails the test at the end.
  js(QStringLiteral("window.errs = []; addEventListener('error', (e) => errs.push(e.message));"
                    "addEventListener('unhandledrejection', (e) => errs.push(String(e.reason)));"));
  PAGE("document.querySelector('#offline').hidden");
  const auto textOf = [](const char *selector) {
    return js(QStringLiteral("document.querySelector('%1').textContent").arg(QString::fromUtf8(selector))).toString();
  };
  click("#libGrid .card[data-id=\"steam:1\"]");
  REQUIRE(textOf("#libGrid .card[data-id=\"steam:1\"] .ttl") == evil);
  REQUIRE(textOf("#dTitle") == evil);
  PAGE("document.querySelector('#dTags').textContent === '<i>tag</i>'");
  PAGE("document.querySelectorAll('#libGrid .ttl *, #dTitle *, #dTags b, #dTags i, img[src=x]').length === 0");

  // Apply goes to the daemon with the selected id and the output's own name.
  PAGE("document.querySelector('#applyBtn').textContent === 'Apply to FAKE-1'");
  click("#applyBtn");
  PAGE("document.querySelector('#applyBtn').textContent === 'Applied'");
  REQUIRE(daemon.paramsOf("wallpaper.apply") == QList<QJsonObject>{(QJsonObject{{"id", "steam:1"}, {"output", "FAKE-1"}})});
  REQUIRE(textOf("#toast span") == evil);
  PAGE("document.querySelector('#dState').textContent === 'Playing on FAKE-1'");
  PAGE("document.querySelector('#dScreens .orow span').textContent.startsWith('<img')");
  REQUIRE(daemon.paramsOf("wallpaper.stop").isEmpty());
  click("#dScreens .orow .btn");
  PAGE("document.querySelector('#dState').textContent === 'Not on a screen'");
  REQUIRE(daemon.paramsOf("wallpaper.stop") == QList<QJsonObject>{(QJsonObject{{"output", "FAKE-1"}})});

  // A preset whose parent is not installed says why and cannot be applied.
  click("#nav [data-open=\"home\"]");
  PAGE("[...document.querySelectorAll('.rail .fbtn')].filter(b => b.textContent.startsWith('Preset')).length === 1");
  PAGE("document.querySelector('#libGrid .card[data-id=\"steam:3\"]').classList.contains('missing')");
  click("#libGrid .card[data-id=\"steam:3\"]");
  PAGE("document.querySelector('#applyBtn').disabled && !document.querySelector('#dWhy').hidden");
  PAGE("document.querySelector('#dWhy').textContent.includes('99')");
  js(QStringLiteral("document.querySelector('#libGrid .card[data-id=\"steam:3\"]')"
                    ".dispatchEvent(new MouseEvent('dblclick'))"));
  waitFor([] { return false; }, 300);
  REQUIRE(daemon.paramsOf("wallpaper.apply").size() == 1);
  click("#libGrid .card[data-id=\"steam:1\"]");
  PAGE("document.querySelector('#dWhy').hidden");

  // Today's daemon: what it cannot do is visible, disabled and says why.
  PAGE("document.querySelector('#pauseAll').disabled && !!document.querySelector('#pauseAll').dataset.why");
  PAGE("document.querySelector('#dockMute').disabled && document.querySelector('#setFull').disabled");
  click("#nav [data-open=\"screens\"]");
  PAGE("document.querySelectorAll('#canvas .mon').length === 1");
  PAGE("document.querySelector('#ox').disabled && document.querySelector('#modeSeg [data-mode=\"clone\"]').disabled");
  PAGE("document.querySelector('#modeNote').textContent.includes('newer version')");

  // Options: labels as text, conditions, one debounced write, reset.
  click("#nav [data-open=\"home\"]");
  click(".acts [data-open=\"options\"]");
  PAGE("document.querySelectorAll('#optRows .row').length === 4");
  REQUIRE(textOf("#optSub") == evil);
  PAGE("[...document.querySelectorAll('#optRows .lb')].map(e => e.textContent).join() === 'Shadow,Tint,Word,Size'");
  PAGE("document.querySelectorAll('#optRows img').length === 0");
  PAGE("document.querySelectorAll('#optRows .row')[1].hidden");
  click("#optRows .knob");
  PAGE("!document.querySelectorAll('#optRows .row')[1].hidden");
  PAGE("document.querySelector('#optCount').textContent === '4 options, 1 changed'");
  REQUIRE(waitFor([&] { return daemon.paramsOf("wallpaper.setProperties").size() == 1; }));
  REQUIRE(daemon.paramsOf("wallpaper.setProperties").first() ==
          QJsonObject({{"id", "steam:1"}, {"values", QJsonObject{{"shadow", true}}}}));
  click("#optReset");
  PAGE("document.querySelector('#optCount').textContent === '4 options, 0 changed'");
  REQUIRE(waitFor([&] { return daemon.paramsOf("wallpaper.setProperties").size() == 2; }));
  // Reset removes the override instead of writing the default back.
  REQUIRE(daemon.paramsOf("wallpaper.setProperties").last().value("values").toObject() ==
          QJsonObject({{"shadow", QJsonValue::Null}}));
  // A slider writes once, when the pointer is released.
  js(QStringLiteral("{ const r = document.querySelector('#optRows input[type=range]');"
                    "r.value = 4; r.dispatchEvent(new Event('input'));"
                    "r.value = 7; r.dispatchEvent(new Event('input')); }"));
  waitFor([] { return false; }, 600);
  REQUIRE(daemon.paramsOf("wallpaper.setProperties").size() == 2);
  js(QStringLiteral("document.querySelector('#optRows input[type=range]').dispatchEvent(new Event('change'))"));
  REQUIRE(waitFor([&] { return daemon.paramsOf("wallpaper.setProperties").size() == 3; }));
  REQUIRE(daemon.paramsOf("wallpaper.setProperties").last().value("values").toObject() ==
          QJsonObject({{"size", 7}}));
  // Speed is a Playback control, not one of the author's rows; it writes on release.
  PAGE("!document.querySelector('#speedRow').hidden && !document.querySelector('#speedR').disabled");
  PAGE("document.querySelector('#speedVal').textContent.startsWith('1.0')");
  js(QStringLiteral("{ const r = document.querySelector('#speedR'); r.value = 25;"
                    "r.dispatchEvent(new Event('input')); r.dispatchEvent(new Event('change')); }"));
  PAGE("document.querySelector('#speedVal').textContent.startsWith('2.5')");
  REQUIRE(waitFor([&] { return daemon.paramsOf("wallpaper.setProperties").size() == 4; }));
  REQUIRE(daemon.paramsOf("wallpaper.setProperties").last().value("values").toObject() ==
          QJsonObject({{"speed", 2.5}}));
  PAGE("window.pwned === undefined");

  // An expired code can be replaced by a new one.
  click("#nav [data-open=\"workshop\"]");
  PAGE("!!document.querySelector('#wsGrid .get')");
  // The Workshop grid takes the column count that lets a 30-item page fill it.
  PAGE("(g => getComputedStyle(g).gridTemplateColumns.split(' ').length === Number(g.style.getPropertyValue('--cols')))"
       "(document.querySelector('#wsGrid'))");
  click("#wsGrid .get");
  PAGE("document.querySelector('#login').dataset.state === 'waiting' && !!document.querySelector('#qrSvg path')");
  write(expire, "x");
  PAGE("document.querySelector('#login').dataset.state === 'expired'");
  REQUIRE(QFile::remove(expire));
  click("#loginAlt");
  PAGE("document.querySelector('#login').dataset.state === 'waiting' && !!document.querySelector('#qrSvg path')");
  PAGE("document.querySelector('#dlbar').classList.contains('on')");
  click("#loginCancel");
  PAGE("!document.querySelector('#dlbar').classList.contains('on')");
  click("#nav [data-open=\"home\"]");
  fakeSteamClient.kill();
  fakeSteamClient.waitForFinished();

  // A download that fails after the phone approved is still reported.
  write(home.filePath(QStringLiteral(".local/share/Steam/logs/connection_log.txt")), "[Logged Off]\n");
  click("#nav [data-open=\"workshop\"]");
  click("#wsGrid .get");
  // Cancel left the closed sheet "waiting": the new code must have opened it.
  PAGE("document.querySelector('#login').classList.contains('open') && "
       "document.querySelector('#login').dataset.state === 'waiting' && !!document.querySelector('#qrSvg path')");
  write(approve, "x");
  PAGE("document.querySelector('#login').dataset.state === 'approved'");
  write(fail, "x");
  PAGE("!document.querySelector('#login').classList.contains('open')");
  PAGE("document.querySelector('#toast b').textContent === 'Download failed'");
  click("#nav [data-open=\"home\"]");

  // The options panel follows the wallpaper that is picked.
  click(".acts [data-open=\"options\"]");
  click("#libGrid .card[data-id=\"steam:2\"]");
  PAGE("document.querySelector('#optSub').textContent === 'Calm water'");
  click("#libGrid .card[data-id=\"steam:1\"]");

  // A setting the daemon refuses is not silently dropped.
  daemon.rejectSettings = true;
  click("#nav [data-open=\"settings\"]");
  click("#gameSeg [data-gaming=\"off\"]");
  PAGE("document.querySelector('#toast b').textContent === 'Could not save the setting'");
  daemon.rejectSettings = false;
  click("#nav [data-open=\"home\"]");

  // The service goes away mid-request: the button is not stuck afterwards.
  daemon.holdApply = true;
  PAGE("!document.querySelector('#applyBtn').disabled");
  click("#applyBtn");
  PAGE("document.querySelector('#applyBtn').disabled");
  daemon.peer->disconnectFromServer();
  PAGE("document.querySelector('#offline').hidden && !document.querySelector('#applyBtn').disabled");
  daemon.holdApply = false;

  // A newer daemon: the same controls come alive.
  daemon.full = true;
  daemon.playing = QStringLiteral("steam:1");
  daemon.calls.clear();
  daemon.peer->disconnectFromServer();
  PAGE("!document.querySelector('#pauseAll').disabled && !document.querySelector('#dockMute').disabled");
  click("#pauseAll");
  PAGE("document.querySelector('#pauseAll').textContent === 'Resume all'");
  REQUIRE(daemon.paramsOf("settings.set").last() == QJsonObject({{"paused", true}}));
  click("#nav [data-open=\"settings\"]");
  PAGE("document.querySelector('#frameVal').textContent === 'GPU direct'");
  click("#nav [data-open=\"screens\"]");
  PAGE("document.querySelector('#scrRows .scr-row').textContent.includes('GPU direct')");

  // Every pause reason is said in plain words, on the screen rows and the state line.
  for (const auto &[reason, words] : std::initializer_list<std::pair<const char *, const char *>>{
           {"user", "you paused it"}, {"fullscreen", "a window is fullscreen"},
           {"maximized", "a window is maximised"}, {"game", "a game is running"},
           {"screen-off", "the screen is off"}, {"locked", "the screen is locked"}}) {
    daemon.pause = reason;
    const QString check = QStringLiteral(
        "document.querySelector('#scrRows .scr-row').textContent.includes('paused: %1')"
        " && document.querySelector('#dScreens .orow b').textContent === 'FAKE-1 · paused: %1'"
        " && document.querySelector('#dState').textContent === 'Paused on FAKE-1: %1'")
        .arg(QString::fromUtf8(words));
    REQUIRE(waitFor([&] { return js(check).toBool(); }));
  }
  // "Always pause" is reported as "game" with no game running.
  click("#nav [data-open=\"settings\"]");
  daemon.pause = "game";
  click("#gameSeg [data-gaming=\"on\"]");
  PAGE("document.querySelector('#dState').textContent === 'Paused on FAKE-1: set to always pause'");
  click("#gameSeg [data-gaming=\"auto\"]");
  daemon.pause.clear();
  daemon.framePath = "shm";
  PAGE("document.querySelector('#frameVal').textContent === 'CPU copy'");
  daemon.framePath = "dmabuf";
  PAGE("document.querySelector('#frameVal').textContent === 'GPU direct'");
  PAGE("document.querySelector('#dState').textContent === 'Playing on FAKE-1'");
  click("#nav [data-open=\"screens\"]");
  PAGE("!document.querySelector('#fitSeg [data-fit=\"fit\"]').disabled");
  click("#fitSeg [data-fit=\"fit\"]");
  REQUIRE(waitFor([&] { return daemon.paramsOf("layout.set").size() == 1; }));
  REQUIRE(daemon.paramsOf("layout.set").first().value("placement").toObject().value("FAKE-1")
              .toObject().value("fit").toString() == "fit");

  // Clone and span report one renderer, "*": every screen row reads it.
  daemon.rowOutput = QStringLiteral("*");
  PAGE("/60 fps.*GPU direct/.test(document.querySelector('#scrRows .scr-row').textContent)");
  daemon.playing = QStringLiteral("steam:2");
  PAGE("document.querySelector('#scrRows .scr-row').textContent.includes('Calm water') && /60 fps/.test(document.querySelector('#scrRows .scr-row').textContent)");
  daemon.playing = QStringLiteral("steam:1");
  daemon.rowOutput = QStringLiteral("FAKE-1");
  PAGE("!document.querySelector('#scrRows .scr-row').textContent.includes('Calm water')");

  // A wallpaper that does not start says why; its screen row offers Stop.
  click("#nav [data-open=\"home\"]");
  click("#libGrid .card[data-id=\"steam:2\"]");
  daemon.crash = QStringLiteral("scene failed: <b>no sky</b>");
  click("#applyBtn");
  PAGE("document.querySelector('#applyBtn').textContent === 'Did not start' && document.querySelector('#applyBtn').disabled");
  PAGE("document.querySelector('#dState').textContent === 'Did not start on FAKE-1'");
  PAGE("!document.querySelector('#dWhy').hidden && document.querySelector('#dWhy').textContent === 'scene failed: <b>no sky</b>'");
  PAGE("document.querySelector('#libGrid .card[data-id=\"steam:2\"] .typ').textContent === 'scene failed: <b>no sky</b>'");
  PAGE("document.querySelector('#libGrid .card[data-id=\"steam:2\"] .badge').textContent === 'Failed'");
  daemon.calls.clear();
  click("#dScreens .orow .btn");
  PAGE("document.querySelector('#dState').textContent === 'Not on a screen'");
  REQUIRE(daemon.paramsOf("wallpaper.stop") == QList<QJsonObject>{(QJsonObject{{"output", "FAKE-1"}})});
  PAGE("document.querySelector('#dWhy').hidden");
  PAGE("document.querySelector('#libGrid .card[data-id=\"steam:2\"] .typ').textContent === 'Video'");
  daemon.crash.clear();

  // A refused Apply stays on the card and in the panel until one succeeds.
  daemon.refuse = QStringLiteral("INVALID_WALLPAPER: no scene.pkg");
  click("#applyBtn");
  PAGE("document.querySelector('#dWhy').textContent === 'no scene.pkg' && !document.querySelector('#dWhy').hidden");
  PAGE("document.querySelector('#libGrid .card[data-id=\"steam:2\"] .typ').textContent === 'no scene.pkg'");
  PAGE("document.querySelector('#libGrid .card[data-id=\"steam:2\"]').title === 'no scene.pkg'");
  PAGE("getComputedStyle(document.querySelector('#libGrid .card[data-id=\"steam:2\"] .typ')).display === 'block'");
  PAGE("document.querySelector('#applyBtn').textContent === 'Apply to FAKE-1' && !document.querySelector('#applyBtn').disabled");
  daemon.refuse.clear();
  click("#applyBtn");
  PAGE("document.querySelector('#applyBtn').textContent === 'Applied' && document.querySelector('#dWhy').hidden");
  PAGE("document.querySelector('#libGrid .card[data-id=\"steam:2\"] .typ').textContent === 'Video'");

  // A daemon that never answers does not leave the button disabled.
  client.setPageCallTimeout(500);
  daemon.holdApply = true;
  click("#libGrid .card[data-id=\"steam:1\"]");
  PAGE("!document.querySelector('#applyBtn').disabled");
  click("#applyBtn");
  PAGE("document.querySelector('#applyBtn').disabled");
  PAGE("document.querySelector('#toast span').textContent === 'The wallpaper service did not answer'");
  PAGE("!document.querySelector('#applyBtn').disabled && document.querySelector('#dWhy').hidden");
  daemon.holdApply = false;
  client.setPageCallTimeout(45000);

  // No daemon: say so, offer Retry.
  daemon.close();
  daemon.peer->disconnectFromServer();
  PAGE("!document.querySelector('#offline').hidden");
  PAGE("document.querySelector('#offTitle').textContent === 'Altpaper Engine is not running'");
  PAGE("!document.querySelector('#offRetry').hidden");
  REQUIRE(daemon.listen(socket));
  click("#offRetry");
  PAGE("document.querySelector('#offline').hidden");


  // ---------- Break tests ----------
  const auto escape = [] {
    js(QStringLiteral("(document.activeElement || document.body).dispatchEvent("
                      "new KeyboardEvent('keydown', {key: 'Escape', bubbles: true}))"));
  };
  // Escape closes the top sheet only, and focus goes back to what opened it.
  click("#nav [data-open=\"home\"]");
  js(QStringLiteral("document.querySelector('.acts [data-open=options]').focus(); document.activeElement.click()"));
  PAGE("document.querySelector('#options').classList.contains('open')");
  escape();
  PAGE("!document.querySelector('#options').classList.contains('open')");
  PAGE("document.activeElement === document.querySelector('.acts [data-open=options]')");
  QFile::remove(approve);
  js(QStringLiteral("document.querySelector('#nav [data-open=workshop]').focus(); document.activeElement.click()"));
  PAGE("!!document.querySelector('#wsGrid .get:not([disabled])')");
  // Focusable once the sheet has faded in.
  PAGE("(document.querySelector('#wsGrid .get').focus(), document.activeElement.matches('#wsGrid .get'))");
  js(QStringLiteral("document.activeElement.click()"));
  PAGE("document.querySelector('#login').classList.contains('open')");
  escape();
  PAGE("!document.querySelector('#login').classList.contains('open')");
  PAGE("document.querySelector('#workshop').classList.contains('open')");
  // Focus does not stay on a button inside the closed dialog.
  PAGE("document.querySelector('#workshop').contains(document.activeElement)");
  escape();
  PAGE("!document.querySelector('#workshop').classList.contains('open')");
  PAGE("document.activeElement === document.querySelector('#nav [data-open=workshop]')");

  // A second screen appears and the first one goes away while Screens is open.
  click("#nav [data-open=\"screens\"]");
  PAGE("document.querySelectorAll('#canvas .mon').length === 1");
  daemon.outputs.append(QJsonObject{{"name", "FAKE-2"},
                                    {"geometry", QJsonObject{{"x", 2560}, {"y", 0}, {"width", 1920}, {"height", 1080}}},
                                    {"bufferScale", 1}});
  PAGE("document.querySelectorAll('#canvas .mon').length === 2");
  daemon.outputs.removeAt(0);
  PAGE("[...document.querySelectorAll('#canvas .mon')].map(m => m.querySelector('.tagname').firstChild.textContent).join() === 'FAKE-2'");
  PAGE("document.querySelector('#applyBtn').textContent === 'Apply to FAKE-2'");
  click("#nav [data-open=\"home\"]");

  // 5000 wallpapers, some without title, tags or preview, one id twice.
  QJsonArray many;
  for (int i = 0; i < 5000; ++i) {
    QJsonObject item{{"id", QStringLiteral("local:%1").arg(i % 4999)}, {"type", i % 3 ? "scene" : "video"}};
    if (i % 7) item.insert("title", QStringLiteral("Item %1").arg(i));
    if (i % 5 == 0) item.insert("tags", QJsonArray{"Anime", QStringLiteral("t%1").arg(i % 50)});
    many.append(item);
  }
  daemon.items = many;
  daemon.useItems = true;
  qint64 cpu = rendererCpuMs();
  const auto spent = [&cpu] {
    const qint64 before = cpu;
    cpu = rendererCpuMs();
    return cpu - before;
  };
  daemon.notify("catalog.changed");
  PAGE("document.querySelectorAll('#libGrid .card').length >= 4999");
  const qint64 firstPaint = spent();
  js(QStringLiteral("{ const q = document.querySelector('#libQ'); q.value = 'Item 4997'; q.dispatchEvent(new Event('input')); }"));
  PAGE("document.querySelectorAll('#libGrid .card').length === 1");
  const qint64 search = spent();
  js(QStringLiteral("{ const q = document.querySelector('#libQ'); q.value = ''; q.dispatchEvent(new Event('input')); }"));
  PAGE("document.querySelectorAll('#libGrid .card').length >= 4999");
  const qint64 clear = spent();
  std::fprintf(stderr, "5000 items, renderer CPU: first paint %lld ms, search %lld ms, clear %lld ms\n",
               firstPaint, search, clear);
  REQUIRE(firstPaint < 5000 && search < 1500 && clear < 3000);
  click("#libGrid .card[data-id=\"local:7\"]");
  PAGE("document.querySelector('#dTitle').textContent === 'local:7'");

  // Property values of the wrong type, and a wallpaper with 198 options.
  QJsonObject big;
  for (int i = 0; i < 198; ++i)
    big.insert(QStringLiteral("p%1").arg(i),
               QJsonObject{{"type", "slider"}, {"text", QStringLiteral("Option %1").arg(i)}, {"value", i},
                           {"order", i}, {"condition", QStringLiteral("p%1.value >= 0").arg(qMax(0, i - 1))}});
  const QJsonObject weird{
      {"a", QJsonObject{{"type", "slider"}, {"text", "A"}, {"value", "abc"}, {"min", "x"}, {"order", 1}}},
      {"b", QJsonObject{{"type", "combo"}, {"text", "B"}, {"options", "nope"}, {"value", 1}, {"order", 2}}},
      {"c", QJsonObject{{"type", "bool"}, {"text", "C"}, {"value", "false"}, {"order", 3}}},
      {"d", QJsonValue::Null},
      {"e", "str"},
      {"f", QJsonObject{{"type", "color"}, {"text", "F"}, {"value", 7}, {"order", 4}}},
      {"g", QJsonObject{{"type", "textinput"}, {"text", QJsonArray{1}}, {"value", QJsonObject{}}, {"order", 5}}},
      {"h", QJsonObject{{"type", "combo"}, {"text", "H"}, {"value", true}, {"order", 6},
                        {"options", QJsonArray{QJsonObject{{"label", "Yes"}, {"value", true}},
                                               QJsonObject{{"label", "No"}, {"value", false}}}}}}};
  daemon.items = QJsonArray{QJsonObject{{"id", "local:weird"}, {"title", "Weird"}, {"type", "scene"}, {"properties", weird}},
                            QJsonObject{{"id", "local:big"}, {"title", "Big"}, {"type", "scene"}, {"properties", big}}};
  daemon.notify("catalog.changed");
  PAGE("document.querySelectorAll('#libGrid .card').length === 2");
  click("#libGrid .card[data-id=\"local:weird\"]");
  click(".acts [data-open=\"options\"]");
  PAGE("document.querySelector('#optSub').textContent === 'Weird'");
  PAGE("document.querySelectorAll('#optRows .row').length === 6");
  // A combo of booleans sends the boolean picked, not its text or index.
  // Combos are in-page lists: the native <select> popup ignores the page's styles.
  PAGE("document.querySelector('#optRows .dd[aria-label=H] span').textContent === 'Yes'");
  click("#optRows .dd[aria-label=H]");
  PAGE("document.querySelectorAll('.ddmenu [role=option]').length === 2");
  PAGE("document.activeElement.textContent === 'Yes'");
  js(QStringLiteral("document.activeElement.dispatchEvent(new KeyboardEvent('keydown', {key: 'ArrowDown', bubbles: true}));"
                    "document.activeElement.dispatchEvent(new KeyboardEvent('keydown', {key: 'Enter', bubbles: true}))"));
  PAGE("!document.querySelector('.ddmenu')");
  PAGE("document.querySelector('#optRows .dd[aria-label=H] span').textContent === 'No'");
  // A combo without options cannot open an empty list.
  PAGE("document.querySelector('#optRows .dd[aria-label=B]').disabled");
  REQUIRE(waitFor([&] {
    const auto sent = daemon.paramsOf("wallpaper.setProperties");
    return !sent.isEmpty() &&
           sent.last().value("values").toObject() == QJsonObject{{"h", false}};
  }));
  click("#libGrid .card[data-id=\"local:big\"]");
  PAGE("document.querySelector('#optCount').textContent === '198 options, 0 changed'");
  PAGE("document.querySelectorAll('#optRows .row:not([hidden])').length === 198");
  click("#nav [data-open=\"home\"]");

  // An empty library says so.
  daemon.items = QJsonArray{};
  daemon.notify("catalog.changed");
  PAGE("document.querySelector('#libGrid .empty b')?.textContent === 'Your library is empty'");
  PAGE("document.querySelector('.detail').hidden");

  const QString errors = js(QStringLiteral("window.errs.join(' | ')")).toString();
  if (!errors.isEmpty()) std::fprintf(stderr, "page errors: %s\n", qPrintable(errors));
  REQUIRE(errors.isEmpty());

  std::puts("ui_page: ok");
  return 0;
}
