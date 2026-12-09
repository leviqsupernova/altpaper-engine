// UI backend (RpcClient + CatalogModel) checks.  No network, no live daemon:
// HOME and every XDG directory point into a temporary directory.
#include "rpc_client.h"

#include <QApplication>
#include <QDir>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTemporaryDir>
#include <QThread>
#include <QUrlQuery>
#include <cstdio>
#include <cstdlib>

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
  model.addWorkshopTags({"1", "2"}, QJsonArray{detail("1", {"Animal", "3840 x 2160"})});
  REQUIRE(model.idsMissingTags().isEmpty());  // a removed item is not asked again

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
  testCatalog(home.path());
  RpcClient client;
  testTagGroups(client);
  std::puts("ui_backend: ok");
  return 0;
}
