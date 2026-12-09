// UI backend (RpcClient + CatalogModel) checks.  No network, no live daemon:
// HOME and every XDG directory point into a temporary directory.
#include "rpc_client.h"

#include <QApplication>
#include <QDir>
#include <QDirIterator>
#include <QElapsedTimer>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLocalServer>
#include <QLocalSocket>
#include <QNetworkProxy>
#include <QProcess>
#include <QSslCertificate>
#include <QSslConfiguration>
#include <QSslKey>
#include <QSslSocket>
#include <QTcpServer>
#include <QTemporaryDir>
#include <QThread>
#include <QUrlQuery>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <zlib.h>

#define REQUIRE(cond)                                                        \
  do {                                                                       \
    if (!(cond)) {                                                           \
      std::fprintf(stderr, "%s:%d: failed: %s\n", __FILE__, __LINE__, #cond); \
      std::exit(1);                                                          \
    }                                                                        \
  } while (0)

static void testBrowseUrl() {
  const QUrl url = workshopBrowseUrl(QStringLiteral(" miku "), 2, {QStringLiteral("everyone")},
                                     {QStringLiteral("Scene"), QStringLiteral("2560 x 1440")},
                                     QStringLiteral("mostrecent"), 7);
  const QUrlQuery q(url);
  REQUIRE(q.queryItemValue("appid") == "431960");
  REQUIRE(q.queryItemValue("p") == "2");
  REQUIRE(q.queryItemValue("browsesort") == "mostrecent");
  REQUIRE(q.queryItemValue("searchtext") == "miku");
  REQUIRE(q.allQueryItemValues("requiredtags[]", QUrl::FullyDecoded) ==
          QStringList({"Scene", "2560 x 1440"}));
  REQUIRE(q.allQueryItemValues("excludedtags[]").contains("Mature"));
  REQUIRE(!q.allQueryItemValues("excludedtags[]").contains("Everyone"));
  REQUIRE(!q.hasQueryItem("days"));

  const auto sortOf = [](const QString &needle, const QString &sort, int days) {
    return QUrlQuery(workshopBrowseUrl(needle, 1, {}, {}, sort, days));
  };
  REQUIRE(sortOf({}, {}, 30).queryItemValue("browsesort") == "trend");
  REQUIRE(sortOf({}, {}, 30).queryItemValue("days") == "30");
  REQUIRE(sortOf({}, "trend", 12345).queryItemValue("days") == "7");
  REQUIRE(sortOf("a", {}, 7).queryItemValue("browsesort") == "textsearch");
  REQUIRE(sortOf({}, "textsearch", 7).queryItemValue("browsesort") == "trend");
  REQUIRE(sortOf({}, "bogus", 7).queryItemValue("browsesort") == "trend");
  REQUIRE(sortOf({}, "toprated", 7).queryItemValue("browsesort") == "toprated");
}

static void testBrowseParse() {
  const QJsonObject data{{"total_pages", 222},
                         {"results", QJsonArray{QJsonObject{{"publishedfileid", "11"}}}}};
  const QJsonObject queryData{
      {"queries",
       QJsonArray{QJsonObject{{"queryKey", QJsonArray{"other"}}},
                  QJsonObject{{"queryKey", QJsonArray{"workshop_browse"}},
                              {"state", QJsonObject{{"data", data}}}}}}};
  const QJsonObject root{
      {"renderContext",
       QJsonObject{{"queryData", QString::fromUtf8(QJsonDocument(queryData).toJson())}}}};
  const QString html = "<html><script type=\"application/json\" id=\"valve-ssr-data\" nonce=\"x\">" +
                       QString::fromUtf8(QJsonDocument(root).toJson()) + "</script></html>";
  QJsonArray results;
  int pages = 0;
  REQUIRE(parseWorkshopBrowse(html, &results, &pages));
  REQUIRE(pages == 222 && results.size() == 1);
  REQUIRE(!parseWorkshopBrowse("<html></html>", &results, &pages));
}

static void testTagGroups(RpcClient &client) {
  QStringList categories;
  QStringList resolutions;
  for (const auto &value : client.workshopTagGroups()) {
    const auto group = value.toMap();
    categories << group.value("category").toString();
    if (categories.last() == "Resolution") resolutions = group.value("tags").toStringList();
  }
  REQUIRE(categories.contains("Type") && categories.contains("Genre"));
  REQUIRE(resolutions.contains("3840 x 2160") && resolutions.contains("Ultrawide 3440 x 1440") &&
          resolutions.contains("Dual 3840 x 1080"));
  REQUIRE(client.workshopSortOptions().size() == 5);
}

static QStringList idsOf(const QVariantList &rows) {
  QStringList out;
  for (const auto &row : rows) out << row.toMap().value("id").toString();
  return out;
}

static QByteArray readFile(const QString &path) {
  QFile file(path);
  REQUIRE(file.open(QIODevice::ReadOnly));
  return file.readAll();
}

static void writeFile(const QString &path, const QByteArray &data) {
  QDir().mkpath(QFileInfo(path).absolutePath());
  QFile file(path);
  REQUIRE(file.open(QIODevice::WriteOnly));
  file.write(data);
}

static void testCatalog(const QString &dir) {
  const auto item = [&dir](const QString &id, const QString &title, const QString &type,
                           const QStringList &tags) {
    const QString root = dir + "/lib/" + QString(id).replace(':', '_');
    QDir().mkpath(root);
    QThread::msleep(30);  // distinct "added" times, in creation order
    return QJsonObject{{"id", id},
                       {"title", title},
                       {"type", type},
                       {"root", root},
                       {"tags", QJsonArray::fromStringList(tags)}};
  };
  const QJsonArray items{item("steam:1", "Zebra", "video", {"Animal"}),
                         item("steam:2", "starlight Anis", "web", {}),
                         item("custom:x", "apple", "scene", {"Anime"})};
  const QString cache = dir + "/cache/tags.json";

  CatalogModel model;
  model.loadTagCache(cache);
  model.setItems(items);
  // Default order is the daemon's: no title is boosted any more.
  REQUIRE(idsOf(model.visibleItems()) == QStringList({"steam:1", "steam:2", "custom:x"}));
  model.setFavorites({"custom:x"});
  model.setItems(items);
  REQUIRE(idsOf(model.visibleItems()).first() == "custom:x");
  model.setFavorites({});
  REQUIRE(model.idsMissingTags() == QStringList({"1", "2"}));

  const auto detail = [](const QString &id, const QStringList &tags) {
    QJsonArray array;
    for (const auto &tag : tags) array.append(QJsonObject{{"tag", tag}});
    return QJsonObject{{"publishedfileid", id}, {"result", 1}, {"tags", array}};
  };
  const auto error = [](const QString &id, int result) {
    return QJsonObject{{"publishedfileid", id}, {"result", result}};
  };
  model.addWorkshopTags({"1", "2", "7"}, QJsonArray{detail("1", {"Animal", "3840 x 2160"}),
                                                    error("2", 9), error("7", 2)});
  REQUIRE(model.idsMissingTags().isEmpty());  // nothing is asked twice in one run

  CatalogModel later;
  later.loadTagCache(cache);
  later.setItems(QJsonArray{items.at(0), items.at(1),
                            QJsonObject{{"id", "steam:7"}, {"title", "t"}}});
  REQUIRE(later.idsMissingTags() == QStringList{"7"});  // 2 is gone for good, 7 is not

  CatalogModel offline;  // second run: everything comes from the cache
  offline.loadTagCache(cache);
  offline.setItems(items);
  REQUIRE(offline.idsMissingTags().isEmpty());
  const auto first = offline.visibleItems().first().toMap();
  REQUIRE(first.value("tags").toStringList() == QStringList({"Animal", "3840 x 2160"}));
  REQUIRE(first.value("resolution").toString() == "3840 x 2160");
  REQUIRE(first.value("addedAt").toLongLong() > 0);

  offline.setFilter("anime");  // free text matches tags
  REQUIRE(idsOf(offline.visibleItems()) == QStringList{"custom:x"});
  offline.setFilter({});
  offline.setTypeFilter("web");
  REQUIRE(idsOf(offline.visibleItems()) == QStringList{"steam:2"});
  offline.setTypeFilter({});
  offline.setTagFilter({"animal"});
  REQUIRE(idsOf(offline.visibleItems()) == QStringList{"steam:1"});
  offline.setTagFilter({"animal", "Anime"});  // every tag must be present
  REQUIRE(offline.visibleItems().isEmpty());
  offline.setTagFilter({});
  offline.setResolutionFilter("3840 x 2160");
  REQUIRE(idsOf(offline.visibleItems()) == QStringList{"steam:1"});
  REQUIRE(offline.rowCount() == 1 && offline.allItems().size() == 3);
  offline.setResolutionFilter({});

  offline.setSortMode("name");
  REQUIRE(idsOf(offline.visibleItems()) == QStringList({"custom:x", "steam:2", "steam:1"}));
  offline.setSortMode("type");
  REQUIRE(idsOf(offline.visibleItems()) == QStringList({"custom:x", "steam:1", "steam:2"}));
  offline.setSortMode("recent");
  REQUIRE(idsOf(offline.visibleItems()) == QStringList({"custom:x", "steam:2", "steam:1"}));
  offline.setSortMode({});

  const QString own = dir + "/anispaper/workshop/steamapps/workshop/content/431960/1";
  const QString folder = dir + "/videos";
  QDir().mkpath(own);
  QDir().mkpath(folder);
  QThread::msleep(30);
  const QJsonObject older{{"id", "custom:old"}, {"title", "old"}, {"root", own}};
  QThread::msleep(30);
  writeFile(folder + "/new.mp4", "x");
  offline.setItems(QJsonArray{
      older, QJsonObject{{"id", "custom:new"}, {"title", "new"}, {"root", folder},
                         {"file", folder + "/new.mp4"}}});
  REQUIRE(offline.visibleItems().first().toMap().value("resolution").toString() == "3840 x 2160");
  offline.setSortMode("recent");
  REQUIRE(idsOf(offline.visibleItems()) == QStringList({"custom:new", "custom:old"}));
}

static const QString url1 = QStringLiteral("https://s.team/q/1/1234567890123456789");
static const QString url2 = QStringLiteral("https://s.team/q/1/9876543210987654321");

static void waitFor(const std::function<bool()> &done);

static void testDaemonCall(const QString &dir) {
  QLocalServer daemon;
  REQUIRE(daemon.listen(QString::fromUtf8(qgetenv("XDG_RUNTIME_DIR")) + "/anispaper.sock"));
  QList<QJsonObject> seen;
  QObject::connect(&daemon, &QLocalServer::newConnection, [&] {
    QLocalSocket *peer = daemon.nextPendingConnection();
    QObject::connect(peer, &QLocalSocket::readyRead, [&, peer] {
      while (peer->canReadLine()) {
        const auto call = QJsonDocument::fromJson(peer->readLine()).object();
        seen << call;
        const QString method = call.value("method").toString();
        QJsonObject reply{{"jsonrpc", "2.0"}, {"id", call.value("id")}};
        if (method == "layout.get") {
          reply.insert("error", QJsonObject{{"code", -32601}, {"message", "method not found"}});
        } else if (method == "catalog.list") {
          reply.insert("result", QJsonArray{QJsonObject{{"id", "steam:9"}, {"title", "t"},
                                                        {"root", dir + "/item9"}}});
        } else if (method == "monitor.list") {
          reply.insert("result", QJsonArray{QJsonObject{{"name", "FAKE-9"}}});
        } else {
          reply.insert("result", QJsonObject{{"fpsCap", 30}});
        }
        peer->write(QJsonDocument(reply).toJson(QJsonDocument::Compact) + '\n');
      }
    });
  });
  writeFile(dir + "/item9/project.json",
            R"({"general":{"properties":{"a":{"type":"slider","value":0.5},"g":{"type":"group"}}}})");

  RpcClient client;
  QHash<int, QList<QVariant>> replies;
  QObject::connect(&client, &RpcClient::daemonReply,
                   [&](int token, const QVariant &result, int code, const QString &error) {
                     replies.insert(token, {result, code, error});
                   });
  waitFor([&] { return client.online() && !client.visibleCatalogItems().isEmpty(); });
  // Nothing is picked by name: first wallpaper, first output.
  waitFor([&] { return !client.selectedOutput().isEmpty(); });
  REQUIRE(client.selectedId() == "steam:9" && client.selectedOutput() == "FAKE-9");
  REQUIRE(client.authorDefaults("steam:9") == QVariantMap({{"a", 0.5}}));
  REQUIRE(client.authorDefaults("steam:none").isEmpty());

  client.daemonCall(1, "settings.get", {});
  client.daemonCall(2, "layout.get", {});
  client.daemonCall(3, "wallpaper.apply", {{"id", "steam:9"}, {"output", "*"}});
  client.daemonCall(4, "steam.install", {{"id", "1"}});  // not for the page
  waitFor([&] { return replies.size() == 4; });
  REQUIRE(replies[1][0].toMap().value("fpsCap").toInt() == 30 && replies[1][1].toInt() == 0);
  REQUIRE(replies[2][1].toInt() == -32601 && !replies[2][2].toString().isEmpty());
  REQUIRE(replies[4][1].toInt() == -32601);
  QJsonObject applied;
  for (const auto &call : seen) {
    REQUIRE(call.value("method").toString() != "steam.install");
    REQUIRE(call.value("method").toString() != "catalog.addFolder");  // no hidden extras
    if (call.value("method") == "wallpaper.apply") applied = call.value("params").toObject();
  }
  REQUIRE(applied == QJsonObject({{"id", "steam:9"}, {"output", "*"}}));

  daemon.close();
}

static void testQrDecode() {
  const QString first = QString::fromUtf8(readFile(DATA_DIR "/steam_qr_1.txt"));
  const QString second = QString::fromUtf8(readFile(DATA_DIR "/steam_qr_2.txt"));
  REQUIRE(decodeSteamQr(first) == url1);
  REQUIRE(decodeSteamQr(first + "\nThe QR code has changed:\n" + second) == url2);
  REQUIRE(decodeSteamQr(first.left(first.size() / 2)).isEmpty());  // still arriving
  REQUIRE(decodeSteamQr("Connecting to Steam3... Done!\n").isEmpty());
  const QStringList grid = steamQrModules(first);
  REQUIRE(grid.size() >= 21 && grid.first().size() == grid.size());
  REQUIRE(grid.first().startsWith("1111111"));  // the finder pattern
  REQUIRE(steamQrModules("Connecting to Steam3... Done!\n").isEmpty());
}

// account.config as DepotDownloader writes it: raw deflate of a protobuf whose
// field 4 is the {account: token} map.
static QByteArray accountConfig(const QByteArray &account) {
  const auto field = [](int number, const QByteArray &value) {
    return QByteArray(1, char(number << 3 | 2)) + char(value.size()) + value;
  };
  const QByteArray plain = field(4, field(1, account) + field(2, "secret-token"));
  z_stream z{};
  REQUIRE(deflateInit2(&z, 9, Z_DEFLATED, -MAX_WBITS, 8, Z_DEFAULT_STRATEGY) == Z_OK);
  QByteArray out(int(deflateBound(&z, uLong(plain.size()))), 0);
  z.next_in = reinterpret_cast<Bytef *>(const_cast<char *>(plain.data()));
  z.avail_in = uInt(plain.size());
  z.next_out = reinterpret_cast<Bytef *>(out.data());
  z.avail_out = uInt(out.size());
  REQUIRE(deflate(&z, Z_FINISH) == Z_STREAM_END);
  out.truncate(int(z.total_out));
  deflateEnd(&z);
  return out;
}

static void testAccountConfig() {
  REQUIRE(steamAccountFromConfig(accountConfig("some_user")) == "some_user");
  REQUIRE(steamAccountFromConfig("garbage").isEmpty());
  REQUIRE(steamAccountFromConfig({}).isEmpty());
}

static void waitFor(const std::function<bool()> &done) {
  QElapsedTimer timer;
  timer.start();
  while (!done() && timer.elapsed() < 10000) QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
  REQUIRE(done());
}

static void waitLong(const std::function<bool()> &done, int ms) {
  QElapsedTimer timer;
  timer.start();
  while (!done() && timer.elapsed() < ms) QCoreApplication::processEvents(QEventLoop::AllEvents, 50);
}

// The whole subscribe flow against a stand-in DepotDownloader.
static void testDownloadFlow(const QString &dir) {
  const QString data = QString::fromUtf8(qgetenv("XDG_DATA_HOME"));
  const QString calls = dir + "/calls";
  writeFile(dir + "/account.config", accountConfig("some_user"));
  const QString fake = data + "/anispaper/depotdownloader/DepotDownloader";
  writeFile(fake, QStringLiteral(R"(#!/bin/sh
echo "$@" >> %1/calls
out=; id=; qr=
while [ $# -gt 0 ]; do
  case $1 in -dir) out=$2 ;; -pubfile) id=$2 ;; -qr) qr=1 ;; esac
  shift
done
store=$XDG_DATA_HOME/IsolatedStorage/a/b/c/AssemFiles
if [ "$id" = 3 ]; then echo "App 431960 (Wallpaper Engine) is not available from this account."; exit 1; fi
if [ "$id" = 4 ]; then cat %2/steam_qr_1.txt; exec sleep 30; fi
if [ -n "$qr" ]; then
  cat %2/steam_qr_1.txt
  sleep 1
  mkdir -p "$store" && cp %1/account.config "$store/"
fi
echo "Got 12 licenses for account!"
echo " 50.00% $out/project.json"
mkdir -p "$out/.DepotDownloader"
echo '{"title":"t"}' > "$out/project.json"
echo "Total downloaded: 1 bytes"
)").arg(dir, DATA_DIR).toUtf8());
  QFile::setPermissions(fake, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner);
  // Keeps the Steam-client fallback off even when the host has Steam running.
  writeFile(dir + "/.local/share/Steam/logs/connection_log.txt", "[Logged Off]\n");

  RpcClient client;
  QStringList urls, succeeded, failed;
  QObject::connect(&client, &RpcClient::steamLoginRequired, [&](const QString &url) { urls << url; });
  QObject::connect(&client, &RpcClient::downloadSucceeded, [&](const QString &id) { succeeded << id; });
  QObject::connect(&client, &RpcClient::downloadFailed,
                   [&](const QString &id, const QString &error) { failed << id + " " + error; });
  const QString content = data + "/anispaper/workshop/steamapps/workshop/content/431960/";

  int approved = 0;
  QObject::connect(&client, &RpcClient::steamLoginApproved, [&] { ++approved; });
  QStringList problems;
  QObject::connect(&client, &RpcClient::steamLoginFailed,
                   [&](const QString &kind) { problems << kind; });
  REQUIRE(!client.signedIn());

  client.subscribeWorkshop("1");  // no login yet: QR
  waitFor([&] { return !urls.isEmpty(); });
  REQUIRE(urls == QStringList{url1} && client.steamLoginUrl() == url1);
  REQUIRE(client.steamLoginQr().size() >= 21);
  waitFor([&] { return !succeeded.isEmpty(); });
  REQUIRE(client.steamLoginUrl().isEmpty() && client.steamLoginQr().isEmpty());
  REQUIRE(approved == 1 && problems.isEmpty() && client.signedIn());
  REQUIRE(QFileInfo::exists(content + "1/project.json"));
  REQUIRE(!QFileInfo::exists(content + "1/.DepotDownloader"));
  REQUIRE(QFile::permissions(content + "1/project.json") & QFileDevice::ReadOther);

  const QString home = data + "/anispaper/steam-login";
  const auto shared = QFileDevice::ReadGroup | QFileDevice::WriteGroup | QFileDevice::ExeGroup |
                      QFileDevice::ReadOther | QFileDevice::WriteOther | QFileDevice::ExeOther;
  const QString stored = home + "/data/IsolatedStorage/a/b/c/AssemFiles/account.config";
  REQUIRE(QFileInfo::exists(stored));
  REQUIRE(!(QFile::permissions(home) & shared) && !(QFile::permissions(stored) & shared));

  client.subscribeWorkshop("2");  // remembered login: no QR
  waitFor([&] { return succeeded.size() == 2; });
  REQUIRE(urls.size() == 1);
  const auto lines = QString::fromUtf8(readFile(calls)).split('\n', Qt::SkipEmptyParts);
  REQUIRE(lines.at(0).contains("-qr") && !lines.at(0).contains("-username"));
  REQUIRE(lines.at(1).contains("-username some_user") && !lines.at(1).contains("-qr"));
  REQUIRE(lines.at(1).contains("-app 431960") && lines.at(1).contains("-remember-password"));

  client.subscribeWorkshop("3");
  waitFor([&] { return !failed.isEmpty(); });
  REQUIRE(failed.first().startsWith("3 ") && failed.first().contains("not available"));
  REQUIRE(!QFileInfo::exists(stored));
  REQUIRE(problems == QStringList{"notowned"} && !client.signedIn());
  client.subscribeWorkshop("4");  // never approved on the phone
  waitFor([&] { return urls.size() == 2; });
  client.subscribeWorkshop("1");
  REQUIRE(failed.size() == 1 && succeeded.last() == "1" && client.downloadActive());
  client.cancelDownload();
  REQUIRE(failed.size() == 2 && failed.last().startsWith("4 "));
  REQUIRE(client.steamLoginUrl().isEmpty() && !client.downloadActive());
  REQUIRE(problems.size() == 1);  // a cancel is not a sign-in problem

  writeFile(stored, accountConfig("some_user"));
  REQUIRE(client.signedIn());
  client.signOut();
  REQUIRE(!client.signedIn() && !QFileInfo::exists(stored));

  // Nothing written outside DepotDownloader's own store may hold the challenge.
  QDirIterator it(data, QDir::Files, QDirIterator::Subdirectories);
  while (it.hasNext()) {
    const QString path = it.next();
    if (path == fake) continue;
    REQUIRE(!readFile(path).contains("s.team"));
  }
}

// Odd endings of a download, against a second stand-in DepotDownloader.
static void testDownloadEdges(const QString &dir) {
  const QString data = QString::fromUtf8(qgetenv("XDG_DATA_HOME"));
  const QString fake = data + "/anispaper/depotdownloader/DepotDownloader";
  const QString calls = dir + "/calls-edges";
  writeFile(fake, QStringLiteral(R"(#!/bin/sh
echo "$@" >> %1
out=; id=; qr=
while [ $# -gt 0 ]; do
  case $1 in -dir) out=$2 ;; -pubfile) id=$2 ;; -qr) qr=1 ;; esac
  shift
done
case $id in
  5) echo "Got 1 licenses for account!"; printf '\377\376garbage\033[31m https://s.team/q/1/5\n'; exit 0 ;;
  6) exec sleep 30 ;;
  7) if [ -z "$qr" ]; then echo "Access token was rejected (AccessDenied)."; exit 1; fi ;;
  8) kill -9 $$ ;;
esac
echo "Got 12 licenses for account!"
[ "$id" = 10 ] && exit 0
mkdir -p "$out"
echo '{"title":"t"}' > "$out/project.json"
)").arg(calls).toUtf8());
  QFile::setPermissions(fake, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner);
  const QString content = data + "/anispaper/workshop/steamapps/workshop/content/431960";
  const QString staging = data + "/anispaper/workshop/steamapps/workshop/anispaper-staging";

  RpcClient client;
  QStringList urls, succeeded, failed;
  QObject::connect(&client, &RpcClient::steamLoginRequired, [&](const QString &url) { urls << url; });
  QObject::connect(&client, &RpcClient::downloadSucceeded, [&](const QString &id) { succeeded << id; });
  QObject::connect(&client, &RpcClient::downloadFailed,
                   [&](const QString &id, const QString &error) { failed << id + " " + error; });
  const auto callCount = [&calls] {
    return QFileInfo::exists(calls) ? readFile(calls).count('\n') : 0;
  };

  // Ends "well" without project.json, printing junk: a failure that says nothing secret.
  client.subscribeWorkshop("5");
  waitFor([&] { return failed.size() == 1; });
  REQUIRE(failed.last().startsWith("5 ") && !failed.last().contains("s.team"));
  REQUIRE(!QFileInfo::exists(content + "/5") && !client.downloadActive());

  client.subscribeWorkshop("8");  // killed by a signal
  waitFor([&] { return failed.size() == 2; });
  REQUIRE(failed.last().startsWith("8 "));

  // Cancelled before it says anything; then a cancel with nothing running.
  client.subscribeWorkshop("6");
  waitFor([&] { return callCount() == 3; });
  client.cancelDownload();
  client.cancelDownload();
  REQUIRE(failed.size() == 3 && failed.last().startsWith("6 ") && !client.downloadActive());

  // Only ASCII digits are Workshop ids.
  client.subscribeWorkshop(QStringLiteral("١٢٣"));
  client.subscribeWorkshop(QStringLiteral("１２"));
  client.subscribeWorkshop("12a");
  QCoreApplication::processEvents();
  REQUIRE(callCount() == 3 && !client.downloadActive() && failed.size() == 3);

  // A stale remembered login: rejected, so it falls back to a fresh QR scan.
  writeFile(data + "/anispaper/steam-login/data/IsolatedStorage/x/AssemFiles/account.config",
            accountConfig("some_user"));
  client.subscribeWorkshop("7");
  waitFor([&] { return succeeded.contains("7"); });
  const auto lines = QString::fromUtf8(readFile(calls)).split('\n', Qt::SkipEmptyParts);
  REQUIRE(lines.at(3).contains("-username some_user") && lines.at(4).contains("-qr"));

  // Leftovers of a crashed run are finished, not refetched from scratch.
  writeFile(staging + "/10/project.json", "{}");
  writeFile(staging + "/10/.DepotDownloader/state", "x");
  client.subscribeWorkshop("10");
  waitFor([&] { return succeeded.contains("10"); });
  REQUIRE(QFileInfo::exists(content + "/10/project.json") &&
          !QFileInfo::exists(content + "/10/.DepotDownloader"));

  // A destination that cannot be written fails cleanly.
  QFile::setPermissions(content, QFileDevice::ReadOwner | QFileDevice::ExeOwner);
  client.subscribeWorkshop("11");
  waitFor([&] { return failed.size() == 4; });
  QFile::setPermissions(content, QFileDevice::ReadOwner | QFileDevice::WriteOwner |
                                     QFileDevice::ExeOwner);
  REQUIRE(failed.last().startsWith("11 ") && !client.downloadActive());

  // An installed item finishes at once; the next download must still show.
  client.subscribeWorkshop("10");
  REQUIRE(succeeded.last() == "10");
  client.subscribeWorkshop("6");
  waitLong([] { return false; }, 1700);
  REQUIRE(client.downloadActive());
  client.subscribeWorkshop("10");  // installed: leaves 6 running
  REQUIRE(client.downloadActive() && failed.size() == 4);
  client.cancelDownload();
  REQUIRE(failed.last().startsWith("6 ") && !client.downloadActive());
}

// Stands in for Steam: an HTTP proxy that answers every tunnelled HTTPS request
// itself, with a throwaway certificate the test trusts.
class FakeSteam : public QTcpServer {
 public:
  std::function<QByteArray(const QByteArray &head)> respond;  // empty reply: never answer
  QList<QByteArray> requests;                                  // request lines
  QSslConfiguration tls;

 protected:
  void incomingConnection(qintptr fd) override {
    auto *socket = new QSslSocket(this);
    socket->setSocketDescriptor(fd);
    socket->setSslConfiguration(tls);
    auto buffer = std::make_shared<QByteArray>();
    connect(socket, &QSslSocket::readyRead, socket, [this, socket, buffer] {
      *buffer += socket->readAll();
      const auto end = buffer->indexOf("\r\n\r\n");
      if (end < 0) return;
      const QByteArray head = buffer->left(end);
      buffer->clear();  // a POST body is not needed
      if (!socket->isEncrypted() && head.startsWith("CONNECT ")) {
        socket->write("HTTP/1.1 200 Connection established\r\n\r\n");
        socket->startServerEncryption();
        return;
      }
      requests << head.left(head.indexOf("\r\n"));
      const QByteArray response = respond ? respond(head) : QByteArray();
      if (response.isEmpty()) return;
      socket->write(response);
      socket->disconnectFromHost();
    });
  }
};

static QByteArray http(int code, const QByteArray &body) {
  return "HTTP/1.1 " + QByteArray::number(code) + " X\r\nContent-Type: text/html\r\n" +
         "Content-Length: " + QByteArray::number(body.size()) + "\r\nConnection: close\r\n\r\n" +
         body;
}

// The browse page as Steam renders it, trimmed to what the parser reads.
static QByteArray browsePage(const QJsonArray &results, int totalPages) {
  const QJsonObject data{{"total_pages", totalPages}, {"results", results}};
  const QJsonObject queryData{
      {"queries", QJsonArray{QJsonObject{{"queryKey", QJsonArray{"workshop_browse"}},
                                         {"state", QJsonObject{{"data", data}}}}}}};
  const QJsonObject root{
      {"renderContext",
       QJsonObject{{"queryData", QString::fromUtf8(QJsonDocument(queryData).toJson())}}}};
  return "<html><script type=\"application/json\" id=\"valve-ssr-data\">" +
         QJsonDocument(root).toJson() + "</script></html>";
}

static void startFakeSteam(FakeSteam &steam, const QString &dir) {
  QProcess openssl;
  openssl.start("openssl", {"req", "-x509", "-newkey", "rsa:2048", "-nodes", "-days", "2",
                            "-subj", "/CN=steamcommunity.com", "-addext",
                            "subjectAltName=DNS:steamcommunity.com,DNS:api.steampowered.com",
                            "-keyout", dir + "/fake.key", "-out", dir + "/fake.crt"});
  REQUIRE(openssl.waitForFinished(30000) && openssl.exitCode() == 0);
  const auto certs = QSslCertificate::fromData(readFile(dir + "/fake.crt"));
  REQUIRE(certs.size() == 1);
  steam.tls = QSslConfiguration::defaultConfiguration();
  steam.tls.setLocalCertificate(certs.first());
  steam.tls.setPrivateKey(QSslKey(readFile(dir + "/fake.key"), QSsl::Rsa));
  auto trusted = QSslConfiguration::defaultConfiguration();
  trusted.addCaCertificates(certs);
  QSslConfiguration::setDefaultConfiguration(trusted);
  REQUIRE(steam.listen(QHostAddress::LocalHost));
  QNetworkProxy::setApplicationProxy({QNetworkProxy::HttpProxy, "127.0.0.1", steam.serverPort()});
}

static void testWorkshopSearch(FakeSteam &steam) {
  RpcClient client;
  const auto search = [&client](const QString &query, int page) {
    client.searchWorkshop(query, page, "everyone");
    waitFor([&client] { return !client.workshopBusy(); });
  };
  const QJsonArray one{QJsonObject{{"publishedfileid", "42"},
                                   {"title", "<img src=x onerror=\"a()\"> & 'q' ✦"},
                                   {"file_size", "86573504"}}};

  steam.respond = [](const QByteArray &) { return http(503, "busy"); };
  search("a", 1);
  REQUIRE(!client.workshopError().isEmpty() && client.workshopItems().isEmpty());

  steam.respond = [](const QByteArray &) {
    return http(200, "<script id=\"valve-ssr-data\">{\"renderContext\":{\"queryData\":\"{");
  };
  search("a", 1);
  REQUIRE(!client.workshopError().isEmpty() && client.workshopItems().isEmpty());

  steam.respond = [](const QByteArray &) { return http(200, "{\"not\":\"html\"}"); };
  search("a", 1);
  REQUIRE(!client.workshopError().isEmpty());

  steam.respond = [](const QByteArray &) { return http(200, browsePage({}, 0)); };
  search("zqxjv", 1);  // no match: Steam says 0 pages
  REQUIRE(!client.workshopError().isEmpty() && client.workshopPageCount() == 1);

  // Past the last page Steam serves its last page; the pager must say so.
  steam.respond = [&one](const QByteArray &) { return http(200, browsePage(one, 1000)); };
  search({}, 9999);
  REQUIRE(client.workshopItems().size() == 1 && client.workshopError().isEmpty());
  REQUIRE(client.workshopPage() <= client.workshopPageCount());

  // Odd and long text reaches Steam intact, titles come back verbatim.
  const QString odd = QStringLiteral("miku & \"q\" +100% #x 初音 a=b/c?") + QString(3000, 'z');
  search(odd, 1);
  const QUrl sent(QString::fromLatin1(steam.requests.last().split(' ').at(1)));
  REQUIRE(QUrlQuery(sent).queryItemValue("searchtext", QUrl::FullyDecoded) == odd);
  REQUIRE(client.workshopItems().first().toMap().value("title").toString() ==
          one.at(0).toObject().value("title").toString());
  REQUIRE(client.workshopItems().first().toMap().value("fileSize").toLongLong() == 86573504);

  // A newer search wins even when the older reply arrives later.
  steam.respond = [&one](const QByteArray &head) {
    return head.contains("searchtext=slow") ? QByteArray() : http(200, browsePage(one, 3));
  };
  client.searchWorkshop("slow", 1, "everyone");
  client.searchWorkshop("fast", 2, "everyone");
  waitFor([&client] { return !client.workshopBusy(); });
  REQUIRE(client.workshopItems().size() == 1 && client.workshopPage() == 2);

  // A stalled connection must not leave the search busy for ever.
  steam.respond = {};
  client.searchWorkshop("stalled", 1, "everyone");
  waitLong([&client] { return !client.workshopBusy(); }, 40000);
  REQUIRE(!client.workshopBusy() && !client.workshopError().isEmpty());
}

// Library tags end to end: a stand-in daemon lists Steam items, FakeSteam
// answers GetPublishedFileDetails, the tag cache starts out corrupt.
static void testTagFetch(FakeSteam &steam) {
  const QString cache = QString::fromUtf8(qgetenv("XDG_CACHE_HOME")) + "/anispaper/workshop-tags.json";
  writeFile(cache, QByteArray("{\"1\":[\"Anime\"", 13) + QByteArray(1, '\0') + "\xff");
  QJsonArray items{QJsonObject{{"id", "steam:1"}, {"title", "a"}},
                   QJsonObject{{"id", "steam:2"}, {"title", "b"}}};
  QLocalServer daemon;
  QLocalSocket *peer = nullptr;
  REQUIRE(daemon.listen(QString::fromUtf8(qgetenv("XDG_RUNTIME_DIR")) + "/anispaper.sock"));
  QObject::connect(&daemon, &QLocalServer::newConnection, [&] {
    peer = daemon.nextPendingConnection();
    QObject::connect(peer, &QLocalSocket::readyRead, [&] {
      while (peer->canReadLine()) {
        const auto call = QJsonDocument::fromJson(peer->readLine()).object();
        const QJsonValue result = call.value("method").toString() == "catalog.list"
                                      ? QJsonValue(items)
                                      : QJsonValue(QJsonObject{});
        peer->write(QJsonDocument(QJsonObject{{"jsonrpc", "2.0"}, {"id", call.value("id")},
                                              {"result", result}})
                        .toJson(QJsonDocument::Compact) +
                    '\n');
      }
    });
  });
  const auto posts = [&steam] {
    return std::count_if(steam.requests.cbegin(), steam.requests.cend(),
                         [](const QByteArray &line) { return line.startsWith("POST "); });
  };
  const auto tagsOf = [](RpcClient &client, const QString &id) {
    for (const auto &row : client.catalogItems())
      if (row.toMap().value("id") == id) return row.toMap().value("tags").toStringList();
    return QStringList{"missing"};
  };
  const auto changed = [&] {
    peer->write(R"({"jsonrpc":"2.0","method":"catalog.changed"})" "\n");
  };

  steam.requests.clear();
  steam.respond = [](const QByteArray &) { return http(500, "{}"); };  // offline-ish first run
  RpcClient client;
  waitFor([&] { return posts() == 1; });
  waitLong([] { return false; }, 300);
  REQUIRE(tagsOf(client, "steam:1").isEmpty());

  steam.respond = [](const QByteArray &) {
    return http(200, R"({"response":{"publishedfiledetails":[
      {"publishedfileid":"1","result":1,"tags":[{"tag":"Anime"},{"tag":"3840 x 2160"}]},
      {"publishedfileid":"2","result":9}]}})");
  };
  changed();
  waitFor([&] { return tagsOf(client, "steam:1").size() == 2; });
  const auto saved = QJsonDocument::fromJson(readFile(cache)).object();
  REQUIRE(saved.value("1").toArray().size() == 2 && saved.value("2").toArray().isEmpty());

  // A read-only cache still tags the new item for this run.
  const QString cacheDir = QFileInfo(cache).absolutePath();
  QFile::setPermissions(cacheDir, QFileDevice::ReadOwner | QFileDevice::ExeOwner);
  items.append(QJsonObject{{"id", "steam:3"}, {"title", "c"}});
  steam.respond = [](const QByteArray &) {
    return http(200, R"({"response":{"publishedfiledetails":[
      {"publishedfileid":"3","result":1,"tags":[{"tag":"Video"}]}]}})");
  };
  changed();
  waitFor([&] { return tagsOf(client, "steam:3") == QStringList{"Video"}; });
  QFile::setPermissions(cacheDir, QFileDevice::ReadOwner | QFileDevice::WriteOwner |
                                      QFileDevice::ExeOwner);
  REQUIRE(!QJsonDocument::fromJson(readFile(cache)).object().contains("3"));
  REQUIRE(posts() == 3);  // 1 and 2 were not asked again
}

// `--apply <wallpaper> <output>`: send it the way the page does, through
// daemonCall, to the daemon in $XDG_RUNTIME_DIR (tests/f4_integration.py).
static int applyThroughClient(int argc, char **argv) {
  qputenv("QT_QPA_PLATFORM", "offscreen");
  QApplication app(argc, argv);
  QNetworkProxy::setApplicationProxy({QNetworkProxy::HttpProxy, "127.0.0.1", 1});  // offline
  RpcClient client;
  int code = -1;
  QString error;
  QObject::connect(&client, &RpcClient::daemonReply,
                   [&](int, const QVariant &, int replyCode, const QString &replyError) {
                     code = replyCode;
                     error = replyError;
                   });
  waitFor([&] { return client.online(); });
  client.daemonCall(1, "wallpaper.apply",
                    {{"id", QString::fromUtf8(argv[2])}, {"output", QString::fromUtf8(argv[3])}});
  waitFor([&] { return code >= 0 || !error.isEmpty(); });
  if (!error.isEmpty()) std::fprintf(stderr, "apply failed: %s\n", qPrintable(error));
  return error.isEmpty() ? 0 : 1;
}

int main(int argc, char **argv) {
  if (argc == 4 && QByteArray(argv[1]) == "--apply") return applyThroughClient(argc, argv);
  QTemporaryDir home;
  REQUIRE(home.isValid());
  qputenv("HOME", home.path().toUtf8());
  for (const char *name : {"XDG_RUNTIME_DIR", "XDG_DATA_HOME", "XDG_CACHE_HOME", "XDG_CONFIG_HOME"}) {
    const QString dir = home.filePath(QString::fromLatin1(name));
    QDir().mkpath(dir);
    QFile::setPermissions(dir, QFileDevice::ReadOwner | QFileDevice::WriteOwner |
                                   QFileDevice::ExeOwner);
    qputenv(name, dir.toUtf8());
  }
  qputenv("QT_QPA_PLATFORM", "offscreen");
  QApplication app(argc, argv);

  testBrowseUrl();
  testBrowseParse();
  QNetworkProxy::setApplicationProxy({QNetworkProxy::HttpProxy, "127.0.0.1", 1});  // offline
  testDaemonCall(home.path());
  testQrDecode();
  testAccountConfig();
  testDownloadFlow(home.path());
  testDownloadEdges(home.path());
  testCatalog(home.path());
  {
    FakeSteam steam;
    startFakeSteam(steam, home.path());
    testWorkshopSearch(steam);
    testTagFetch(steam);
    QNetworkProxy::setApplicationProxy({QNetworkProxy::HttpProxy, "127.0.0.1", 1});
  }
  RpcClient client;
  testTagGroups(client);
  std::puts("ui_backend: ok");
  return 0;
}
