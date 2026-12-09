// UI backend (RpcClient + CatalogModel) checks.  No network, no live daemon:
// HOME and every XDG directory point into a temporary directory.
#include "rpc_client.h"

#include <QApplication>
#include <QDir>
#include <QDirIterator>
#include <QElapsedTimer>
#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkProxy>
#include <QTemporaryDir>
#include <QThread>
#include <QUrlQuery>
#include <cstdio>
#include <cstdlib>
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

static void testQrDecode() {
  const QString first = QString::fromUtf8(readFile(DATA_DIR "/steam_qr_1.txt"));
  const QString second = QString::fromUtf8(readFile(DATA_DIR "/steam_qr_2.txt"));
  REQUIRE(decodeSteamQr(first) == url1);
  REQUIRE(decodeSteamQr(first + "\nThe QR code has changed:\n" + second) == url2);
  REQUIRE(decodeSteamQr(first.left(first.size() / 2)).isEmpty());  // still arriving
  REQUIRE(decodeSteamQr("Connecting to Steam3... Done!\n").isEmpty());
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

  client.subscribeWorkshop("1");  // no login yet: QR
  waitFor([&] { return !urls.isEmpty(); });
  REQUIRE(urls == QStringList{url1} && client.steamLoginUrl() == url1);
  waitFor([&] { return !succeeded.isEmpty(); });
  REQUIRE(client.steamLoginUrl().isEmpty());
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
  client.subscribeWorkshop("4");  // never approved on the phone
  waitFor([&] { return urls.size() == 2; });
  client.subscribeWorkshop("1");
  REQUIRE(failed.size() == 1 && succeeded.last() == "1" && client.downloadActive());
  client.cancelDownload();
  REQUIRE(failed.size() == 2 && failed.last().startsWith("4 "));
  REQUIRE(client.steamLoginUrl().isEmpty() && !client.downloadActive());

  // Nothing written outside DepotDownloader's own store may hold the challenge.
  QDirIterator it(data, QDir::Files, QDirIterator::Subdirectories);
  while (it.hasNext()) {
    const QString path = it.next();
    if (path == fake) continue;
    REQUIRE(!readFile(path).contains("s.team"));
  }
}

int main(int argc, char **argv) {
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
  testQrDecode();
  testAccountConfig();
  testDownloadFlow(home.path());
  testCatalog(home.path());
  RpcClient client;
  testTagGroups(client);
  std::puts("ui_backend: ok");
  return 0;
}
