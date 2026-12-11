#include "rpc_client.h"

#include <algorithm>
#include <climits>
#include <sys/stat.h>
#include <zlib.h>
#include <QCoreApplication>
#include <QDateTime>
#include <QDesktopServices>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QPointer>
#include <QProcess>
#include <QProcessEnvironment>
#include <QRegularExpression>
#include <QSet>
#include <QStandardPaths>
#include <QUrl>
#include <QUrlQuery>
#include <QVariantMap>
#include <QVector>
#include <QtGlobal>

namespace {
QString socketPath() {
  const auto runtime = QStandardPaths::writableLocation(QStandardPaths::RuntimeLocation);
  if (runtime.isEmpty()) return {};
  return runtime + QStringLiteral("/altpaper.sock");
}

void fillMonitors(const QJsonValue &result, QVariantList *monitors, QStringList *names) {
  monitors->clear();
  names->clear();
  if (!result.isArray()) return;
  for (const auto &value : result.toArray()) {
    const auto object = value.toObject();
    monitors->append(object.toVariantMap());
    names->append(object.value("name").toString());
  }
}

QString previewUrl(const QString &path) {
  if (path.isEmpty()) return {};
  if (path.startsWith(QLatin1String("http://")) ||
      path.startsWith(QLatin1String("https://")) ||
      path.startsWith(QLatin1String("altpaper:"))) {
    return path;
  }
  QString local = path;
  if (local.startsWith(QLatin1String("file:"))) local = QUrl(local).toLocalFile();
  const QFileInfo info(local);
  if (!info.exists()) return {};
  QUrl url;
  url.setScheme(QStringLiteral("altpaper"));
  url.setHost(QStringLiteral("preview"));
  url.setPath(info.canonicalFilePath());
  QUrlQuery query;
  query.addQueryItem(QStringLiteral("p"), info.canonicalFilePath());
  url.setQuery(query);
  return QString::fromLatin1(url.toEncoded());
}

QString depotDownloaderBinary() {
  return QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation) +
         QStringLiteral("/altpaper/depotdownloader/DepotDownloader");
}

// DepotDownloader runs with this as HOME; the remembered login lives under it.
QString steamLoginHome() {
  return QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation) +
         QStringLiteral("/altpaper/steam-login");
}

QString rememberedSteamAccount() {
  QDirIterator it(steamLoginHome() + QStringLiteral("/data/IsolatedStorage"),
                  {QStringLiteral("account.config")}, QDir::Files, QDirIterator::Subdirectories);
  while (it.hasNext()) {
    QFile file(it.next());
    if (!file.open(QIODevice::ReadOnly)) continue;
    const QString account = steamAccountFromConfig(file.read(1 << 20));
    if (!account.isEmpty()) return account;
  }
  return {};
}

QStringList wallpaperEngineManifests() {
  QStringList acfs;
  auto add = [&acfs](const QString &path) {
    const QString clean = QDir::cleanPath(path);
    if (QFileInfo::exists(clean) && QFileInfo(clean).isFile() && !acfs.contains(clean))
      acfs << clean;
  };
  const QStringList vdfs{
      QDir::homePath() + QStringLiteral("/.local/share/Steam/steamapps/libraryfolders.vdf"),
      QDir::homePath() + QStringLiteral("/.local/share/Steam/config/libraryfolders.vdf"),
  };
  QRegularExpression rx(QStringLiteral("\\\"path\\\"\\s*\\\"((?:\\\\.|[^\\\"])*)\\\""));
  for (const auto &vdf : vdfs) {
    QFile file(vdf);
    if (!file.open(QIODevice::ReadOnly)) continue;
    const QString text = QString::fromUtf8(file.readAll());
    auto it = rx.globalMatch(text);
    while (it.hasNext()) {
      QString path = it.next().captured(1);
      path.replace(QStringLiteral("\\\\"), QStringLiteral("\\"));
      add(path + QStringLiteral("/steamapps/appmanifest_431960.acf"));
    }
  }
  add(QDir::homePath() + QStringLiteral("/.local/share/Steam/steamapps/appmanifest_431960.acf"));
  add(QDir::homePath() + QStringLiteral("/.steam/steam/steamapps/appmanifest_431960.acf"));
  const QFileInfo workshop(QDir::homePath() +
                           QStringLiteral("/.local/share/Steam/steamapps/workshop/content/431960"));
  QDir dir(workshop.canonicalFilePath());
  if (!dir.path().isEmpty() && dir.cdUp() && dir.cdUp() && dir.cdUp())
    add(dir.filePath(QStringLiteral("appmanifest_431960.acf")));
  return acfs;
}

QString workshopInstallRoot() {
  return QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation) +
         QStringLiteral("/altpaper/workshop");
}

QString workshopItemDir(const QString &id) {
  return workshopInstallRoot() + QStringLiteral("/steamapps/workshop/content/431960/") + id;
}

QString ugcHelperPath() {
  return QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation) +
         QStringLiteral("/altpaper/steam-ugc/workshop-download.py");
}

QString ensureUgcHelper() {
  const QString dest = ugcHelperPath();
  QDir().mkpath(QFileInfo(dest).absolutePath());
  const QStringList srcs{
#ifdef ALTPAPER_SOURCE_DIR
      QStringLiteral(ALTPAPER_SOURCE_DIR "/scripts/altpaper-workshop-download.py"),
#endif
      QCoreApplication::applicationDirPath() + QStringLiteral("/altpaper-workshop-download.py"),
      QDir::currentPath() + QStringLiteral("/scripts/altpaper-workshop-download.py"),
  };
  for (const auto &src : srcs) {
    if (!QFileInfo::exists(src)) continue;
    if (QFileInfo(dest).exists() && QFileInfo(src).lastModified() <= QFileInfo(dest).lastModified())
      return dest;
    QFile::remove(dest);
    if (QFile::copy(src, dest)) {
      QFile::setPermissions(dest, QFileDevice::ReadOwner | QFileDevice::WriteOwner |
                                      QFileDevice::ExeOwner | QFileDevice::ReadUser |
                                      QFileDevice::ExeUser);
      return dest;
    }
  }
  return QFileInfo::exists(dest) ? dest : QString();
}

QSet<QString> parseWorkshopRatings(const QString &csv) {
  static const QSet<QString> known{QStringLiteral("everyone"), QStringLiteral("questionable"),
                                   QStringLiteral("mature"), QStringLiteral("adult")};
  QSet<QString> out;
  for (const auto &part : csv.split(QLatin1Char(','), Qt::SkipEmptyParts)) {
    const QString key = part.trimmed().toLower();
    if (known.contains(key)) out.insert(key);
  }
  return out;
}

int ratingRank(const QString &rating) {
  if (rating == QLatin1String("adult")) return 3;
  if (rating == QLatin1String("mature")) return 2;
  if (rating == QLatin1String("questionable")) return 1;
  return 0;
}

QString ratingFromTagList(const QJsonArray &tags) {
  QString rating = QStringLiteral("everyone");
  int rank = 0;
  for (const auto &tagValue : tags) {
    const QString tag = (tagValue.isObject()
                             ? tagValue.toObject().value(QStringLiteral("tag")).toString()
                             : tagValue.toString())
                            .trimmed()
                            .toLower();
    const int next = ratingRank(tag);
    if (next > rank) {
      rank = next;
      rating = tag;
    }
  }
  return rating;
}

void addSteamRoot(QString steamRoot, QStringList *roots) {
  steamRoot = QDir::cleanPath(steamRoot);
  if (steamRoot.isEmpty()) return;
  const QString content = steamRoot + QStringLiteral("/steamapps/workshop/content/431960");
  const QFileInfo info(content);
  if (!info.exists() || !info.isDir()) return;
  const QString canonical = info.canonicalFilePath();
  if (!canonical.isEmpty() && !roots->contains(canonical)) roots->append(canonical);
}

QStringList steamWorkshopRoots() {
  QStringList roots;
  addSteamRoot(QDir::homePath() + QStringLiteral("/.local/share/Steam"), &roots);
  addSteamRoot(QDir::homePath() + QStringLiteral("/.steam/steam"), &roots);
  addSteamRoot(workshopInstallRoot(), &roots);
  const QStringList vdfs{
      QDir::homePath() + QStringLiteral("/.local/share/Steam/steamapps/libraryfolders.vdf"),
      QDir::homePath() + QStringLiteral("/.local/share/Steam/config/libraryfolders.vdf"),
  };
  QRegularExpression rx(QStringLiteral("\\\"path\\\"\\s*\\\"((?:\\\\.|[^\\\"])*)\\\""));
  for (const auto &vdf : vdfs) {
    QFile file(vdf);
    if (!file.open(QIODevice::ReadOnly)) continue;
    const QString text = QString::fromUtf8(file.readAll());
    auto it = rx.globalMatch(text);
    while (it.hasNext()) {
      QString path = it.next().captured(1);
      path.replace(QStringLiteral("\\\\"), QStringLiteral("\\"));
      addSteamRoot(path, &roots);
    }
  }
  return roots;
}

QString workshopDownloadDest(const QString &id) {
  const auto roots = steamWorkshopRoots();
  if (!roots.isEmpty()) return roots.at(0) + QLatin1Char('/') + id;
  return workshopItemDir(id);
}

// Partial downloads live next to content/, on the same disk but outside what
// the daemon scans, until DepotDownloader finishes.
QString depotStagingDir(const QString &dest) {
  const QFileInfo target(dest);
  return QDir::cleanPath(target.absolutePath() + QStringLiteral("/../../altpaper-staging/") +
                         target.fileName());
}

// The 0077 umask protects the login store; wallpapers get ordinary permissions.
void makeReadable(const QString &dir) {
  const QFileDevice::Permissions file = QFileDevice::ReadOwner | QFileDevice::WriteOwner |
                                        QFileDevice::ReadGroup | QFileDevice::ReadOther;
  const QFileDevice::Permissions folder =
      file | QFileDevice::ExeOwner | QFileDevice::ExeGroup | QFileDevice::ExeOther;
  QFile::setPermissions(dir, folder);
  QDirIterator it(dir, QDir::AllEntries | QDir::Hidden | QDir::NoDotAndDotDot,
                  QDirIterator::Subdirectories);
  while (it.hasNext()) {
    it.next();
    if (!it.fileInfo().isSymLink())
      QFile::setPermissions(it.filePath(), it.fileInfo().isDir() ? folder : file);
  }
}

QProcessEnvironment depotEnvironment() {
  QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
  for (const auto &name : {"LD_LIBRARY_PATH", "LD_PRELOAD", "QT_PLUGIN_PATH",
                           "QT_QPA_PLATFORM_PLUGIN_PATH", "STEAM_COMPAT_CLIENT_INSTALL_PATH"})
    env.remove(QString::fromLatin1(name));
  env.insert(QStringLiteral("HOME"), steamLoginHome());
  env.insert(QStringLiteral("XDG_DATA_HOME"), steamLoginHome() + QStringLiteral("/data"));
  // Also keeps the progress percentages in a fixed number format.
  env.insert(QStringLiteral("DOTNET_SYSTEM_GLOBALIZATION_INVARIANT"), QStringLiteral("1"));
  return env;
}

// Last line of output that says something, safe to show.
QString depotError(const QString &output) {
  static const QRegularExpression url(QStringLiteral("https?://\\S+"));
  const auto lines = output.split(QLatin1Char('\n'), Qt::SkipEmptyParts);
  for (auto it = lines.crbegin(); it != lines.crend(); ++it) {
    QString line = it->trimmed();
    if (line.isEmpty() || line.startsWith(QLatin1String("Disconnected")) ||
        line.contains(QChar(0x2588)))
      continue;
    return line.replace(url, QStringLiteral("<url>")).left(200);
  }
  return QStringLiteral("sin detalle");
}

QString findProjectJsonDir(const QString &root) {
  if (root.isEmpty() || !QFileInfo::exists(root)) return {};
  if (QFileInfo::exists(root + QStringLiteral("/project.json"))) return root;
  QDirIterator it(root, QStringList{QStringLiteral("project.json")}, QDir::Files,
                  QDirIterator::Subdirectories);
  if (!it.hasNext()) return {};
  it.next();
  return QFileInfo(it.filePath()).absolutePath();
}

QString findInstalledWorkshopItem(const QString &id) {
  QStringList candidates{workshopItemDir(id)};
  for (const auto &root : steamWorkshopRoots()) {
    const QString dir = root + QLatin1Char('/') + id;
    if (!candidates.contains(dir)) candidates << dir;
  }
  for (const auto &dir : candidates) {
    const QString found = findProjectJsonDir(dir);
    if (!found.isEmpty()) return found;
  }
  return {};
}

bool installDownload(const QString &staging, const QString &dest) {
  QDir(staging + QStringLiteral("/.DepotDownloader")).removeRecursively();
  if (findProjectJsonDir(staging).isEmpty()) return false;
  makeReadable(staging);
  QDir().mkpath(QFileInfo(dest).absolutePath());
  if (QFileInfo::exists(dest) && !QDir().rmdir(dest)) {
    // An incomplete earlier copy: keep it out of the way instead of deleting it.
    const QString aside = staging + QStringLiteral(".previous");
    QDir(aside).removeRecursively();
    if (!QDir().rename(dest, aside)) return false;
  }
  return QDir().rename(staging, dest);
}

qint64 directoryBytes(const QString &path) {
  if (path.isEmpty() || !QFileInfo::exists(path)) return 0;
  qint64 total = 0;
  QDirIterator it(path, QDir::Files, QDirIterator::Subdirectories);
  while (it.hasNext()) {
    it.next();
    total += it.fileInfo().size();
  }
  return total;
}

QString workshopDownloadsDir(const QString &contentRoot, const QString &id) {
  QDir dir(contentRoot);
  if (!dir.cdUp() || !dir.cdUp()) return {};
  return dir.filePath(QStringLiteral("downloads/431960/") + id);
}

qint64 workshopBytesOnDisk(const QString &id) {
  qint64 have = directoryBytes(workshopItemDir(id));
  for (const auto &root : steamWorkshopRoots()) {
    have = qMax(have, directoryBytes(root + QLatin1Char('/') + id));
    have = qMax(have, directoryBytes(workshopDownloadsDir(root, id)));
  }
  return have;
}

bool workshopStagingBusy() {
  for (const auto &root : steamWorkshopRoots()) {
    QDir dir(root);
    if (!dir.cdUp() || !dir.cdUp()) continue;
    QDir downloads(dir.filePath(QStringLiteral("downloads/431960")));
    if (!downloads.exists()) continue;
    if (!downloads.entryList(QDir::Dirs | QDir::Files | QDir::NoDotAndDotDot).isEmpty())
      return true;
  }
  return false;
}

}  // namespace

bool isSteamCommandLine(const QByteArray &cmdline) {
  // NUL-separated argv.  The lengths are given: from "\0steam" alone Qt would
  // read an empty string, which every command line ends with.
  return cmdline.contains("steamwebhelper") || cmdline.contains("ubuntu12_32/steam") ||
         cmdline.contains("/usr/bin/steam") || cmdline == QByteArrayView("steam\0", 6) ||
         cmdline.endsWith(QByteArrayView("\0steam\0", 7));
}

namespace {

bool steamProcessRunning() {
  QDir proc(QStringLiteral("/proc"));
  for (const auto &entry : proc.entryList(QDir::Dirs | QDir::NoDotAndDotDot)) {
    QFile cmd(QStringLiteral("/proc/%1/cmdline").arg(entry));
    if (!cmd.open(QIODevice::ReadOnly)) continue;
    const QByteArray raw = cmd.readAll();
    if (isSteamCommandLine(raw)) return true;
  }
  return false;
}

bool steamClientLoggedOn() {
  if (!steamProcessRunning()) return false;
  const QString logPath =
      QDir::homePath() + QStringLiteral("/.local/share/Steam/logs/connection_log.txt");
  QFile log(logPath);
  if (!log.open(QIODevice::ReadOnly)) return steamProcessRunning();
  const qint64 size = log.size();
  if (size > 16384) log.seek(size - 16384);
  const QString text = QString::fromUtf8(log.readAll());
  const int on = text.lastIndexOf(QStringLiteral("[Logged On"));
  const int off = text.lastIndexOf(QStringLiteral("[Logged Off"));
  return on > off;
}

void ensureWallpaperEngineVisibleToSteam() {
  const QStringList acfs = wallpaperEngineManifests();
  if (acfs.isEmpty()) return;
  const QFileInfo acf(acfs.first());
  const QString discoApps = acf.absolutePath();
  const QString we = discoApps + QStringLiteral("/common/wallpaper_engine");
  const QString homeApps =
      QDir::homePath() + QStringLiteral("/.local/share/Steam/steamapps");
  QDir().mkpath(homeApps + QStringLiteral("/common"));
  const QString homeWe = homeApps + QStringLiteral("/common/wallpaper_engine");
  const QString homeAcf = homeApps + QStringLiteral("/appmanifest_431960.acf");
  if (QFileInfo::exists(we) && !QFileInfo::exists(homeWe)) QFile::link(we, homeWe);
  if (acf.exists() && !QFileInfo::exists(homeAcf)) QFile::copy(acf.absoluteFilePath(), homeAcf);
  QFile homeManifest(homeAcf);
  if (homeManifest.open(QIODevice::ReadOnly)) {
    QString text = QString::fromUtf8(homeManifest.readAll());
    homeManifest.close();
    if (!text.contains(QStringLiteral("platform_override_source"))) {
      text.replace(QStringLiteral("\"language\"\t\t\"spanish\""),
                   QStringLiteral("\"language\"\t\t\"spanish\"\n\t\t\"platform_override_source\"\t\t"
                                  "\"windows\"\n\t\t\"platform_override_dest\"\t\t\"linux\""));
      if (homeManifest.open(QIODevice::WriteOnly | QIODevice::Truncate))
        homeManifest.write(text.toUtf8());
    }
  }
}

constexpr std::pair<const char *, const char *> workshopSorts[] = {
    {"trend", "Most popular"},          {"mostrecent", "Most recent"},
    {"totaluniquesubscribers", "Most subscribed"}, {"toprated", "Top rated"},
    {"textsearch", "Text relevance"}};
constexpr int trendPeriods[] = {1, 7, 30, 90, 180, 365};  // days

QByteArray browserUserAgent() {
  return QByteArrayLiteral("Mozilla/5.0 (X11; Linux x86_64) AppleWebKit/537.36 "
                           "(KHTML, like Gecko) Chrome/128.0.0.0 Safari/537.36");
}

QString tagCachePath() {
  return QStandardPaths::writableLocation(QStandardPaths::GenericCacheLocation) +
         QStringLiteral("/altpaper/workshop-tags.json");
}

// The rows of a GetPublishedFileDetails reply; empty on any error.
QJsonArray fileDetails(QNetworkReply *reply) {
  if (reply->error() != QNetworkReply::NoError) return {};
  return QJsonDocument::fromJson(reply->readAll())
      .object()
      .value(QStringLiteral("response"))
      .toObject()
      .value(QStringLiteral("publishedfiledetails"))
      .toArray();
}

}  // namespace

QUrl workshopBrowseUrl(const QString &query, int page, const QSet<QString> &ratings,
                       const QStringList &tags, const QString &sort, int days) {
  const QString needle = query.trimmed();
  QString order = sort;
  if (order.isEmpty() && !needle.isEmpty()) order = QStringLiteral("textsearch");
  const bool known = std::any_of(std::begin(workshopSorts), std::end(workshopSorts),
                                 [&order](const auto &s) { return order == QLatin1String(s.first); });
  if (!known || (order == QLatin1String("textsearch") && needle.isEmpty()))
    order = QStringLiteral("trend");

  QUrlQuery items;
  items.addQueryItem(QStringLiteral("appid"), QStringLiteral("431960"));
  items.addQueryItem(QStringLiteral("section"), QStringLiteral("readytouseitems"));
  items.addQueryItem(QStringLiteral("p"), QString::number(qMax(1, page)));
  items.addQueryItem(QStringLiteral("browsesort"), order);
  if (order == QLatin1String("trend")) {
    const bool listed =
        std::find(std::begin(trendPeriods), std::end(trendPeriods), days) != std::end(trendPeriods);
    items.addQueryItem(QStringLiteral("days"), QString::number(listed ? days : 7));
  }
  const auto encoded = [](const QString &value) {
    return QString::fromLatin1(QUrl::toPercentEncoding(value));
  };
  if (!needle.isEmpty()) items.addQueryItem(QStringLiteral("searchtext"), encoded(needle));
  for (const auto &tag : tags) {
    if (!tag.trimmed().isEmpty())
      items.addQueryItem(QStringLiteral("requiredtags[]"), encoded(tag.trimmed()));
  }
  for (const auto &tag : {QStringLiteral("Everyone"), QStringLiteral("Questionable"),
                          QStringLiteral("Mature"), QStringLiteral("Adult")}) {
    if (!ratings.contains(tag.toLower()))
      items.addQueryItem(QStringLiteral("excludedtags[]"), tag);
  }
  QUrl url(QStringLiteral("https://steamcommunity.com/workshop/browse/"));
  url.setQuery(items);
  return url;
}

// The browse page is server-rendered React: results sit in a JSON blob.
bool parseWorkshopBrowse(const QString &html, QJsonArray *results, int *totalPages) {
  static const QRegularExpression open(QStringLiteral("<script[^>]*id=\"valve-ssr-data\"[^>]*>"));
  const auto match = open.match(html);
  if (!match.hasMatch()) return false;
  const qsizetype end = html.indexOf(QLatin1String("</script>"), match.capturedEnd());
  if (end < 0) return false;
  const auto root = QJsonDocument::fromJson(
      html.mid(match.capturedEnd(), end - match.capturedEnd()).toUtf8());
  const QString queryData =
      root.object().value("renderContext").toObject().value("queryData").toString();
  const auto queries =
      QJsonDocument::fromJson(queryData.toUtf8()).object().value("queries").toArray();
  for (const auto &value : queries) {
    const auto query = value.toObject();
    if (query.value("queryKey").toArray().at(0).toString() != QLatin1String("workshop_browse"))
      continue;
    const auto data = query.value("state").toObject().value("data").toObject();
    if (!data.value("results").isArray()) return false;
    *results = data.value("results").toArray();
    *totalPages = qMax(1, data.value("total_pages").toInt(1));
    return true;
  }
  return false;
}

// DepotDownloader only prints the login challenge as block art, so read the QR back.
// Its matrix is exact: no error correction needed, one data block up to version 5.
QStringList steamQrModules(const QString &output) {
  const qsizetype marker = output.lastIndexOf(QLatin1String("sign in with this QR code:"));
  if (marker < 0) return {};
  QList<QStringView> rows;  // art rows, two characters per module
  const auto lines = QStringView(output).mid(marker).split(u'\n');
  for (qsizetype i = 1; i < lines.size(); ++i) {
    QStringView line = lines.at(i);
    if (line.endsWith(u'\r')) line.chop(1);
    if (std::any_of(line.begin(), line.end(), [](QChar c) { return c != u' ' && c != u'█'; }))
      break;
    rows.append(line);
  }
  int top = -1, bottom = -1, left = INT_MAX, right = -1;
  for (int y = 0; y < rows.size(); ++y) {
    const int first = int(rows[y].indexOf(u'█'));
    if (first < 0) continue;
    if (top < 0) top = y;
    bottom = y;
    left = qMin(left, first);
    right = qMax(right, int(rows[y].lastIndexOf(u'█')));
  }
  const int n = bottom - top + 1;
  // shortcut: versions 1-5 (about 100 URL bytes); Steam's challenge URL needs 3.
  if (top < 0 || n < 21 || n > 37 || (n - 17) % 4 != 0 || (right - left + 1) != 2 * n) return {};
  QStringList modules;
  for (int y = 0; y < n; ++y) {
    const QStringView row = rows[top + y];
    QString line(n, u'0');
    for (int x = 0; x < n; ++x) {
      const int column = left + 2 * x;
      if (column < row.size() && row[column] == u'█') line[x] = u'1';
    }
    modules << line;
  }
  return modules;
}

QString decodeSteamQr(const QString &output) {
  const QStringList modules = steamQrModules(output);
  const int n = int(modules.size());
  if (n == 0) return {};
  const auto dark = [&modules](int x, int y) { return modules[y][x] == u'1'; };

  int format = 0;
  for (int i = 10; i <= 14; ++i) format |= int(dark(14 - i, 8)) << (i - 10);
  const int mask = (format ^ 0x15) & 7;
  const auto masked = [mask](int x, int y) {
    switch (mask) {
      case 0: return (x + y) % 2 == 0;
      case 1: return y % 2 == 0;
      case 2: return x % 3 == 0;
      case 3: return (x + y) % 3 == 0;
      case 4: return (x / 3 + y / 2) % 2 == 0;
      case 5: return x * y % 2 + x * y % 3 == 0;
      case 6: return (x * y % 2 + x * y % 3) % 2 == 0;
      default: return ((x + y) % 2 + x * y % 3) % 2 == 0;
    }
  };
  const auto reserved = [n](int x, int y) {
    if ((x < 9 && y < 9) || (x >= n - 8 && y < 9) || (x < 9 && y >= n - 8)) return true;
    if (x == 6 || y == 6) return true;
    return n > 21 && qAbs(x - (n - 7)) <= 2 && qAbs(y - (n - 7)) <= 2;
  };

  QByteArray bits;
  for (int col = n - 1; col >= 1; col -= 2) {
    if (col == 6) col = 5;
    const bool upward = ((col + 1) & 2) == 0;
    for (int step = 0; step < n; ++step) {
      const int y = upward ? n - 1 - step : step;
      for (int x = col; x >= col - 1; --x) {
        if (!reserved(x, y)) bits.append(char(dark(x, y) != masked(x, y)));
      }
    }
  }
  const auto read = [&bits](qsizetype at, int count) {
    int value = 0;
    for (int i = 0; i < count; ++i) value = value * 2 + bits.at(at + i);
    return value;
  };
  if (bits.size() < 12 || read(0, 4) != 4) return {};  // byte mode only
  const int length = read(4, 8);
  if (12 + 8 * length > bits.size()) return {};
  QByteArray text;
  for (int i = 0; i < length; ++i) text.append(char(read(12 + 8 * i, 8)));
  const QString url = QString::fromLatin1(text);
  return url.startsWith(QLatin1String("https://s.team/")) ? url : QString();
}

// account.config is a raw-deflated protobuf; field 4 maps account name to token.
QString steamAccountFromConfig(const QByteArray &config) {
  z_stream stream{};
  if (inflateInit2(&stream, -MAX_WBITS) != Z_OK) return {};
  QByteArray plain(1 << 16, Qt::Uninitialized);
  stream.next_in = reinterpret_cast<Bytef *>(const_cast<char *>(config.data()));
  stream.avail_in = static_cast<uInt>(config.size());
  stream.next_out = reinterpret_cast<Bytef *>(plain.data());
  stream.avail_out = static_cast<uInt>(plain.size());
  const int status = inflate(&stream, Z_FINISH);
  plain.truncate(static_cast<qsizetype>(stream.total_out));
  inflateEnd(&stream);
  if (status != Z_STREAM_END) return {};

  // First length-delimited field `wanted` of a protobuf message.
  const auto field = [](const QByteArray &message, quint64 wanted) -> QByteArray {
    qsizetype at = 0;
    const auto varint = [&message, &at] {
      quint64 value = 0;
      for (int shift = 0; at < message.size() && shift < 64; shift += 7) {
        const auto byte = static_cast<quint8>(message[at++]);
        value |= quint64(byte & 0x7f) << shift;
        if (byte < 0x80) break;
      }
      return value;
    };
    while (at < message.size()) {
      const quint64 key = varint();
      if ((key & 7) == 2) {
        const quint64 length = varint();
        if (length > quint64(message.size() - at)) break;
        if (key >> 3 == wanted) return message.mid(at, qsizetype(length));
        at += qsizetype(length);
      } else if ((key & 7) == 0) {
        varint();
      } else {
        break;  // the store has no other wire types
      }
    }
    return {};
  };
  const QString account = QString::fromUtf8(field(field(plain, 4), 1));
  static const QRegularExpression valid(QStringLiteral("^[A-Za-z0-9_]{1,64}$"));
  return valid.match(account).hasMatch() ? account : QString();
}

RpcClient::~RpcClient() {
  // Orderly shutdown while every member is still alive.  Without this, an
  // in-flight QNetworkReply/QLocalSocket finished-signal fires
  // mid-destruction and its lambda touches already-destroyed members
  // ("corrupted double-linked list" abort on exit).
  reconnect_.stop();
  settingsDebounce_.stop();
  statusPoll_.stop();
  downloadPoll_.stop();
  catalog_.disconnect(this);
  socket_.disconnect(this);
  socket_.abort();
  socket_.close();
  pending_.clear();
  workshopInstallBusy_ = false;
  downloadId_.clear();
  if (tagsReply_) {
    tagsReply_->disconnect(this);
    tagsReply_->abort();
  }
  if (workshopBrowseReply_) {
    workshopBrowseReply_->disconnect(this);
    workshopBrowseReply_->abort();
  }
  stopDepot();
  stopUgcProcess();
}

RpcClient::RpcClient(QObject *parent) : QObject(parent) {
  reconnect_.setInterval(1500);
  reconnect_.setSingleShot(false);
  connect(&reconnect_, &QTimer::timeout, this, &RpcClient::connectDaemon);
  catalog_.loadTagCache(tagCachePath());
  // Steam can hold a connection open without sending anything.
  http_.setTransferTimeout(15000);
  settingsDebounce_.setInterval(250);
  settingsDebounce_.setSingleShot(true);
  connect(&settingsDebounce_, &QTimer::timeout, this, &RpcClient::pushSettings);
  statusPoll_.setInterval(1000);
  connect(&statusPoll_, &QTimer::timeout, this, &RpcClient::pollStatus);
  connect(&socket_, &QLocalSocket::connected, this, [this] {
    buffer_.clear();
    setOnline(true, QStringLiteral("Conectada a altpaperd"));
    bootstrap();
    statusPoll_.start();
  });
  connect(&socket_, &QLocalSocket::readyRead, this, &RpcClient::flushLines);
  connect(&socket_, &QLocalSocket::errorOccurred, this, [this](QLocalSocket::LocalSocketError) {
    disconnectDaemon(socket_.errorString());
  });
  connect(&socket_, &QLocalSocket::disconnected, this,
          [this] { disconnectDaemon(QStringLiteral("altpaperd cerró la conexión")); });
  connectDaemon();
  reconnect_.start();
  connect(&catalog_, &CatalogModel::countChanged, this, &RpcClient::catalogChanged);
  loginTimeout_.setSingleShot(true);
  loginTimeout_.setInterval(5 * 60 * 1000);
  connect(&loginTimeout_, &QTimer::timeout, this, [this] {
    emit steamLoginFailed(steamLoginUrl_.isEmpty() ? QStringLiteral("offline")
                                                   : QStringLiteral("expired"));
    finishWorkshopInstall(downloadId_, false,
                          QStringLiteral("El inicio de sesión de Steam venció. Probá de nuevo."));
  });
  downloadPoll_.setInterval(300);
  connect(&downloadPoll_, &QTimer::timeout, this, &RpcClient::pollDownloadProgress);
}

void RpcClient::setFilter(const QString &filter) {
  if (catalog_.filter() == filter) return;
  catalog_.setFilter(filter);
  emit filterChanged();
}

void RpcClient::setTypeFilter(const QString &type) {
  if (catalog_.typeFilter() == type) return;
  catalog_.setTypeFilter(type);
  emit filterChanged();
}

void RpcClient::setTagFilter(const QStringList &tags) {
  if (catalog_.tagFilter() == tags) return;
  catalog_.setTagFilter(tags);
  emit filterChanged();
}

void RpcClient::setResolutionFilter(const QString &resolution) {
  if (catalog_.resolutionFilter() == resolution) return;
  catalog_.setResolutionFilter(resolution);
  emit filterChanged();
}

void RpcClient::setSortMode(const QString &mode) {
  if (catalog_.sortMode() == mode) return;
  catalog_.setSortMode(mode);
  emit filterChanged();
}

void RpcClient::setSelectedId(const QString &id) {
  if (selectedId_ == id) return;
  selectedId_ = id;
  emit selectedIdChanged();
}

void RpcClient::setSelectedOutput(const QString &output) {
  if (selectedOutput_ == output) return;
  selectedOutput_ = output;
  emit selectedOutputChanged();
}

void RpcClient::setVolumePercent(int percent) {
  const int bounded = qBound(0, percent, 100);
  if (volumePercent_ == bounded) return;
  volumePercent_ = bounded;
  emit volumePercentChanged();
  settingsDebounce_.start();
}

void RpcClient::setFpsCap(int fps) {
  const int bounded = qBound(1, fps, 60);
  if (fpsCap_ == bounded) return;
  fpsCap_ = bounded;
  emit fpsCapChanged();
  settingsDebounce_.start();
}

void RpcClient::pushSettings() {
  send("settings.set",
       {{"defaultVolume", volumePercent_ / 100.0}, {"fpsCap", fpsCap_}},
       [this](const QJsonValue &, const QString &error) {
         if (!error.isEmpty()) { setToast(error); emit settingsRejected(error); }
       });
}

void RpcClient::pollStatus() {
  // The daemon sends no event when a screen is plugged in or removed.
  send("monitor.list", {}, [this](const QJsonValue &result, const QString &) {
    if (!result.isArray()) return;
    QVariantList monitors;
    QStringList names;
    fillMonitors(result, &monitors, &names);
    if (monitors == monitors_) return;
    monitors_ = monitors;
    monitorNames_ = names;
    emit monitorsChanged();
  });
  send("status.get", {}, [this](const QJsonValue &result, const QString &) {
    if (!result.isObject()) return;
    const auto object = result.toObject();
    const auto renderers = object.value("renderers").toArray();
    QStringList parts;
    QVariantList nextRenderers;
    for (const auto &value : renderers) {
      const auto row = value.toObject();
      nextRenderers.append(row.toVariantMap());
      const auto name = row.value("output").toString();
      const double fps = row.value("fps").toDouble();
      if (name.isEmpty()) continue;
      parts << QStringLiteral("%1 %2 fps").arg(name).arg(fps, 0, 'f', 0);
    }
    if (liveRenderers_ != nextRenderers) {
      liveRenderers_ = nextRenderers;
      emit liveRenderersChanged();
    }
    const auto gaming = object.value("gaming").toObject();
    const bool active = gaming.value("active").toBool();
    if (gamingActive_ != active) {
      gamingActive_ = active;
      emit gamingActiveChanged();
    }
    const QString mode = gaming.value("mode").toString(gamingMode_);
    if (!mode.isEmpty() && gamingMode_ != mode) {
      gamingMode_ = mode;
      emit gamingModeChanged();
    }
    const QString line = parts.isEmpty() ? QStringLiteral("sin renderer") : parts.join(QStringLiteral(" · "));
    if (measuredFps_ != line) {
      measuredFps_ = line;
      emit measuredFpsChanged();
    }
    setStatusLine(QStringLiteral("%1 renderer(s) · %2").arg(renderers.size()).arg(line));
  });
}

void RpcClient::applySelected() {
  if (selectedId_.isEmpty() || selectedOutput_.isEmpty()) {
    setToast(QStringLiteral("Elegí un wallpaper y un monitor."));
    return;
  }
  setApplying(true);
  send("wallpaper.apply", {{"id", selectedId_}, {"output", selectedOutput_}},
       [this](const QJsonValue &, const QString &error) {
         setApplying(false);
         if (!error.isEmpty()) {
           // Expected, non-fatal states read as guidance instead of surfacing
           // the raw renderer-unavailable RPC error on every attempt.
           if (error.startsWith(QStringLiteral("renderer unavailable: static"))) {
             setToast(QStringLiteral("Las imágenes estáticas son previews del "
                                     "catálogo, no wallpapers animados."));
           } else if (error.startsWith(QStringLiteral("renderer unavailable"))) {
             setToast(QStringLiteral("Ese wallpaper no tiene renderer disponible "
                                     "(proyecto dañado o tipo no soportado). "
                                     "Revisá el journal de altpaper."));
           } else if (error == QStringLiteral("safe mode active")) {
             setToast(QStringLiteral("Modo seguro activo: detené el wallpaper y "
                                     "volvé a aplicarlo para reintentar."));
           } else {
             setToast(error);
           }
           return;
         }
         setToast(QStringLiteral("Wallpaper aplicado en %1").arg(selectedOutput_));
         send("monitor.list", {}, [this](const QJsonValue &result, const QString &) {
           fillMonitors(result, &monitors_, &monitorNames_);
           emit monitorsChanged();
         });
       });
}

void RpcClient::stopSelected() {
  if (selectedOutput_.isEmpty()) {
    setToast(QStringLiteral("Elegí un monitor."));
    return;
  }
  send("wallpaper.stop", {{"output", selectedOutput_}},
       [this](const QJsonValue &, const QString &error) {
         setToast(error.isEmpty() ? QStringLiteral("Wallpaper detenido") : error);
       });
}

void RpcClient::refreshCatalog() {
  send("catalog.refresh", {}, [this](const QJsonValue &, const QString &error) {
    if (!error.isEmpty()) setToast(error);
    else setToast(QStringLiteral("Rescan del catálogo programado"));
  });
}

void RpcClient::dismissToast() { setToast({}); }

static QVariantList withPreviewUrls(QVariantList items) {
  for (auto &value : items) {
    auto row = value.toMap();
    row.insert(QStringLiteral("preview"), previewUrl(row.value("preview").toString()));
    value = row;
  }
  return items;
}

QVariantList RpcClient::catalogItems() const { return withPreviewUrls(catalog_.allItems()); }

QVariantList RpcClient::visibleCatalogItems() const {
  return withPreviewUrls(catalog_.visibleItems());
}

QVariantMap RpcClient::itemProperties(const QString &id) const {
  return catalog_.itemById(id).value(QStringLiteral("properties")).toObject().toVariantMap();
}

void RpcClient::applyWallpaper(const QString &id, const QString &output) {
  setSelectedId(id);
  QString out = output.trimmed();
  if (out.isEmpty() || (!monitorNames_.isEmpty() && !monitorNames_.contains(out))) {
    if (!selectedOutput_.isEmpty())
      out = selectedOutput_;
    else if (!monitorNames_.isEmpty())
      out = monitorNames_.first();
  }
  setSelectedOutput(out);
  applySelected();
}

void RpcClient::stopWallpaper(const QString &output) {
  setSelectedOutput(output);
  stopSelected();
}

void RpcClient::setGamingMode(const QString &mode) {
  const QString normalized = mode.trimmed().toLower();
  const QString next = (normalized == QStringLiteral("on") ||
                        normalized == QStringLiteral("off") ||
                        normalized == QStringLiteral("auto"))
                           ? normalized
                           : QStringLiteral("auto");
  if (gamingMode_ != next) {
    gamingMode_ = next;
    emit gamingModeChanged();
  }
  send("settings.set", {{"gamingMode", next}}, [this](const QJsonValue &, const QString &error) {
    if (!error.isEmpty()) { setToast(error); emit settingsRejected(error); }
  });
}

void RpcClient::setGamingBlacklist(const QStringList &patterns) {
  QStringList normalized;
  for (const QString &raw : patterns) {
    const QString pattern = raw.trimmed().toLower();
    if (pattern.size() < 2 || pattern.size() > 128) continue;
    if (!normalized.contains(pattern)) normalized << pattern;
    if (normalized.size() >= 64) break;
  }
  if (gamingBlacklist_ != normalized) {
    gamingBlacklist_ = normalized;
    emit gamingBlacklistChanged();
  }
  QJsonArray payload;
  for (const QString &pattern : normalized) payload << pattern;
  send("settings.set", {{"gamingBlacklist", payload}}, [this](const QJsonValue &, const QString &error) {
    if (!error.isEmpty()) { setToast(error); emit settingsRejected(error); }
  });
}

void RpcClient::setWallpaperProperties(const QString &id, const QVariantMap &values) {
  if (id.trimmed().isEmpty() || values.isEmpty()) return;
  send("wallpaper.setProperties",
       {{"id", id}, {"values", QJsonObject::fromVariantMap(values)}},
       [this](const QJsonValue &, const QString &error) {
         if (!error.isEmpty()) setToast(error);
       });
}

void RpcClient::setWallpaperProperty(const QString &id, const QString &key,
                                    const QVariant &value) {
  if (id.trimmed().isEmpty() || key.trimmed().isEmpty()) return;
  QVariantMap values;
  values.insert(key, value);
  setWallpaperProperties(id, values);
}

QVariantList RpcClient::wallpaperPropertyRows(const QString &id) const {
  const QJsonObject schema =
      catalog_.itemById(id).value(QStringLiteral("properties")).toObject();
  struct Row {
    int order = 0;
    QString key;
    QVariantMap map;
  };
  QVector<Row> rows;
  rows.reserve(schema.size());
  const QSet<QString> types{QStringLiteral("bool"), QStringLiteral("slider"),
                            QStringLiteral("color"), QStringLiteral("combo"),
                            QStringLiteral("textinput"), QStringLiteral("file"),
                            QStringLiteral("directory")};
  for (auto it = schema.begin(); it != schema.end(); ++it) {
    if (!it.value().isObject()) continue;
    const QJsonObject prop = it.value().toObject();
    const QString type = prop.value(QStringLiteral("type")).toString();
    if (!types.contains(type) || prop.value(QStringLiteral("hidden")).toBool()) continue;
    QVariantMap row;
    row.insert(QStringLiteral("key"), it.key());
    row.insert(QStringLiteral("type"), type);
    row.insert(QStringLiteral("text"),
               prop.value(QStringLiteral("text")).toString(it.key()));
    row.insert(QStringLiteral("value"), prop.value(QStringLiteral("value")).toVariant());
    row.insert(QStringLiteral("min"), prop.value(QStringLiteral("min")).toDouble(0));
    row.insert(QStringLiteral("max"), prop.value(QStringLiteral("max")).toDouble(100));
    const double step = prop.value(QStringLiteral("step")).toDouble(1);
    row.insert(QStringLiteral("step"), step > 0 ? step : 1.0);
    QVariantList options;
    for (const auto &optValue : prop.value(QStringLiteral("options")).toArray()) {
      if (optValue.isObject()) {
        const auto opt = optValue.toObject();
        QVariantMap mapped;
        mapped.insert(QStringLiteral("label"),
                      opt.value(QStringLiteral("label"))
                          .toString(opt.value(QStringLiteral("text")).toString()));
        mapped.insert(QStringLiteral("value"), opt.value(QStringLiteral("value")).toVariant());
        options.append(mapped);
      } else {
        QVariantMap mapped;
        mapped.insert(QStringLiteral("label"), optValue.toVariant().toString());
        mapped.insert(QStringLiteral("value"), optValue.toVariant());
        options.append(mapped);
      }
    }
    row.insert(QStringLiteral("options"), options);
    rows.push_back(Row{prop.value(QStringLiteral("order")).toInt(0), it.key(), row});
  }
  std::sort(rows.begin(), rows.end(), [](const Row &a, const Row &b) {
    if (a.order != b.order) return a.order < b.order;
    return a.key < b.key;
  });
  QVariantList out;
  for (const auto &row : rows) out.append(row.map);
  return out;
}

void RpcClient::openExternal(const QString &url) {
  if (url.startsWith(QLatin1String("steam:"), Qt::CaseInsensitive)) {
    setToast(QStringLiteral("La suscripción es en Altpaper Engine, no en Steam."));
    return;
  }
  QDesktopServices::openUrl(QUrl(url));
}

void RpcClient::setWorkshopBusy(bool busy) {
  if (workshopBusy_ == busy) return;
  workshopBusy_ = busy;
  emit workshopBusyChanged();
}

void RpcClient::setWorkshopError(const QString &error) {
  if (workshopError_ == error) return;
  workshopError_ = error;
  emit workshopErrorChanged();
}

void RpcClient::subscribeWorkshop(const QString &publishedFileId) {
  const QString id = publishedFileId.trimmed();
  if (id.isEmpty() || id.size() > 20) return;
  for (const QChar ch : id) {
    if (ch < u'0' || ch > u'9') return;  // isDigit() also takes other scripts' digits
  }
  if (workshopInstallBusy_ && downloadId_ == id) {
    if (!steamLoginUrl_.isEmpty()) emit steamLoginRequired(steamLoginUrl_);
    else if (!depotProcess_) openSteamForWorkshop();
    return;
  }
  const bool installed = !findInstalledWorkshopItem(id).isEmpty() ||
                         !catalog_.itemById(QStringLiteral("steam:") + id).isEmpty();
  if (workshopInstallBusy_) {
    if (installed) {  // leave the running download alone
      setToast(QStringLiteral("Ese wallpaper ya está en el catálogo."));
      emit downloadSucceeded(id);
      return;
    }
    cancelDownload();
  }
  workshopInstallBusy_ = true;
  downloadId_ = id;
  downloadExpectedBytes_ = expectedDownloadBytes(id);
  downloadWaitUntilMs_ = 0;
  downloadLastBytes_ = 0;
  if (installed) {
    finishWorkshopInstall(id, true, {});
    setToast(QStringLiteral("Ese wallpaper ya está en el catálogo."));
    return;
  }
  setDownload(true, 0, QStringLiteral("Preparando descarga…"));
  setToast(QStringLiteral("Descargando wallpaper…"));
  lastSteamPokeMs_ = 0;
  fetchDownloadSize(id);
  if (QFileInfo(depotDownloaderBinary()).isExecutable()) {
    startDepotDownload(id, false);
  } else {
    startSteamClientWait(id);
  }
}

void RpcClient::finishWorkshopInstall(QString id, bool ok, const QString &detail) {
  if (!workshopInstallBusy_) return;
  downloadPoll_.stop();
  workshopInstallBusy_ = false;
  downloadWaitUntilMs_ = 0;
  downloadId_.clear();
  stopDepot();
  stopUgcProcess();
  emit signedInChanged();
  if (!ok) {
    setDownload(false, 0, {});
    const QString error =
        detail.isEmpty() ? QStringLiteral("No se pudo descargar el wallpaper.") : detail;
    setToast(error);
    emit downloadFailed(id, error);
    return;
  }
  setDownload(true, 100, QStringLiteral("Listo"));
  QString folder = QFileInfo(findInstalledWorkshopItem(id)).absolutePath();
  if (folder.isEmpty()) {
    folder = workshopInstallRoot() + QStringLiteral("/steamapps/workshop/content/431960");
  }
  if (QDir(folder).exists()) {
    send("catalog.addFolder", {{"path", folder}}, {});
  }
  refreshCatalog();
  setToast(QStringLiteral("Listo — %1 ya está en el catálogo.").arg(id));
  emit downloadSucceeded(id);
  QTimer::singleShot(1400, this, [this] {
    if (!workshopInstallBusy_) setDownload(false, 0, {});  // not a newer download's bar
  });
}

QNetworkReply *RpcClient::requestFileDetails(const QStringList &ids) {
  QUrlQuery body;
  body.addQueryItem(QStringLiteral("itemcount"), QString::number(ids.size()));
  for (int i = 0; i < ids.size(); ++i)
    body.addQueryItem(QStringLiteral("publishedfileids[%1]").arg(i), ids.at(i));
  QNetworkRequest request(QUrl(QStringLiteral(
      "https://api.steampowered.com/ISteamRemoteStorage/GetPublishedFileDetails/v1/")));
  request.setHeader(QNetworkRequest::ContentTypeHeader,
                    QStringLiteral("application/x-www-form-urlencoded;charset=UTF-8"));
  request.setHeader(QNetworkRequest::UserAgentHeader, browserUserAgent());
  return http_.post(request, body.query(QUrl::FullyEncoded).toUtf8());
}

void RpcClient::fetchCatalogTags() {
  if (tagsReply_) return;
  const QStringList ids = catalog_.idsMissingTags().mid(0, 100);
  if (ids.isEmpty()) return;
  auto *reply = requestFileDetails(ids);
  tagsReply_ = reply;
  connect(reply, &QNetworkReply::finished, this, [this, reply, ids] {
    tagsReply_.clear();
    reply->deleteLater();
    const auto details = fileDetails(reply);
    if (details.isEmpty()) return;  // retried on the next catalog load
    catalog_.addWorkshopTags(ids, details);
    fetchCatalogTags();
  });
}

void RpcClient::fetchDownloadSize(const QString &id) {
  if (downloadExpectedBytes_ > 0) return;
  auto *reply = requestFileDetails({id});
  connect(reply, &QNetworkReply::finished, this, [this, reply, id] {
    reply->deleteLater();
    if (!workshopInstallBusy_ || downloadId_ != id) return;
    const auto details = fileDetails(reply);
    if (details.isEmpty()) return;
    const qint64 size =
        details.at(0).toObject().value(QStringLiteral("file_size")).toVariant().toLongLong();
    if (size > 0) downloadExpectedBytes_ = size;
  });
}

void RpcClient::cancelDownload() {
  if (workshopInstallBusy_)
    finishWorkshopInstall(downloadId_, false, QStringLiteral("Descarga cancelada."));
}

bool RpcClient::signedIn() const { return !rememberedSteamAccount().isEmpty(); }

void RpcClient::signOut() {
  if (depotProcess_) cancelDownload();  // it would write the login back
  forgetSteamLogin();
}

void RpcClient::forgetSteamLogin() {
  QDir(steamLoginHome() + QStringLiteral("/data/IsolatedStorage")).removeRecursively();
  emit signedInChanged();
}

void RpcClient::daemonCall(int token, const QString &method, const QVariantMap &params) {
  static const QStringList allowed{
      "catalog.refresh", "catalog.addFolder",   "monitor.list",   "settings.get",
      "settings.set",    "status.get",          "layout.get",     "layout.set",
      "wallpaper.apply", "wallpaper.stop",      "wallpaper.setProperties"};
  // Queued, so the page never gets a reply from inside its own call.
  pageCalls_.insert(token);
  const auto answer = [this, token](const QVariant &result, int code, const QString &error) {
    QTimer::singleShot(0, this, [this, token, result, code, error] {
      if (!pageCalls_.remove(token)) return;  // already timed out or dropped
      emit daemonReply(token, result, code, error);
    });
  };
  if (!allowed.contains(method)) {
    answer({}, -32601, QStringLiteral("method not allowed"));
    return;
  }
  send(method, QJsonObject::fromVariantMap(params),
       [this, answer](const QJsonValue &result, const QString &error) {
         answer(result.toVariant(), lastErrorCode_, error);
       });
  // A hung daemon must not leave the page's control disabled.
  QTimer::singleShot(pageCallTimeoutMs_, this, [answer] {
    answer({}, 0, QStringLiteral("The wallpaper service did not answer"));
  });
}

QVariantMap RpcClient::authorDefaults(const QString &id) const {
  const auto readProject = [](const QString &root) {
    QFile file(root + QStringLiteral("/project.json"));
    if (root.isEmpty() || !file.open(QIODevice::ReadOnly)) return QJsonObject{};
    return QJsonDocument::fromJson(file.read(8 << 20)).object();
  };
  const QJsonObject item = catalog_.itemById(id);
  const QJsonObject properties = readProject(item.value(QStringLiteral("root")).toString())
                                     .value(QStringLiteral("general"))
                                     .toObject()
                                     .value(QStringLiteral("properties"))
                                     .toObject();
  QVariantMap values;
  for (auto it = properties.begin(); it != properties.end(); ++it) {
    const QJsonObject property = it.value().toObject();
    if (property.contains(QStringLiteral("value")))
      values.insert(it.key(), property.value(QStringLiteral("value")).toVariant());
  }
  // A Workshop preset (its root is the parent's folder) starts from its own
  // values; file ones are relative to its folder and reported in full.
  if (!item.value(QStringLiteral("dependency")).toString().isEmpty() &&
      id.startsWith(QLatin1String("steam:"))) {
    const QString dir = findInstalledWorkshopItem(id.mid(6));
    const QJsonObject preset = readProject(dir).value(QStringLiteral("preset")).toObject();
    for (auto it = preset.begin(); it != preset.end(); ++it) {
      if (!values.contains(it.key())) continue;
      QVariant value = it.value().toVariant();
      const QString type = properties.value(it.key()).toObject().value(QStringLiteral("type")).toString();
      const bool isPath = type == QLatin1String("file") || type == QLatin1String("scenetexture") ||
                          type == QLatin1String("directory");
      if (isPath && !value.toString().isEmpty())
        value = QFileInfo(dir + QLatin1Char('/') + value.toString()).canonicalFilePath();
      values.insert(it.key(), value);
    }
  }
  return values;
}

void RpcClient::choosePath(int token, bool directory) {
  auto *dialog = new QFileDialog;
  dialog->setAttribute(Qt::WA_DeleteOnClose);
  dialog->setFileMode(directory ? QFileDialog::Directory : QFileDialog::ExistingFile);
  connect(dialog, &QFileDialog::fileSelected, this,
          [this, token](const QString &path) { emit pathChosen(token, path); });
  dialog->open();
}

void RpcClient::setSteamLoginUrl(const QString &url) {
  if (steamLoginUrl_ == url) return;
  steamLoginUrl_ = url;
  emit steamLoginUrlChanged();
}

// With a remembered login DepotDownloader downloads straight away; without one
// it prints a QR challenge and waits for the phone.
void RpcClient::startDepotDownload(const QString &id, bool forceQr) {
  const QString home = steamLoginHome();
  // Fixed for this download: Steam may add a library folder while it runs.
  const QString dest = workshopDownloadDest(id);
  const QString staging = depotStagingDir(dest);
  if (!QDir().mkpath(home) ||
      !QFile::setPermissions(home, QFileDevice::ReadOwner | QFileDevice::WriteOwner |
                                       QFileDevice::ExeOwner) ||
      !QDir().mkpath(staging)) {
    finishWorkshopInstall(id, false,
                          QStringLiteral("No se pudo preparar la carpeta de descarga."));
    return;
  }
  const QString account = forceQr ? QString() : rememberedSteamAccount();
  QStringList args{QStringLiteral("-app"),     QStringLiteral("431960"),
                   QStringLiteral("-pubfile"), id,
                   QStringLiteral("-dir"),     staging,
                   QStringLiteral("-loginid"), QStringLiteral("4319601"),
                   QStringLiteral("-remember-password")};
  if (account.isEmpty())
    args << QStringLiteral("-qr");
  else
    args << QStringLiteral("-username") << account;

  depotOutput_.clear();
  depotLoggedIn_ = false;
  auto *process = new QProcess(this);
  depotProcess_ = process;
  process->setProcessChannelMode(QProcess::MergedChannels);
  process->setProcessEnvironment(depotEnvironment());
  process->setWorkingDirectory(home);
  process->setStandardInputFile(QProcess::nullDevice());  // never answer a password prompt
  process->setChildProcessModifier([] { ::umask(0077); });
  const bool usedQr = account.isEmpty();
  connect(process, &QProcess::readyRead, this, &RpcClient::readDepotOutput);
  connect(process, &QProcess::finished, this,
          [this, id, dest, usedQr](int code, QProcess::ExitStatus status) {
            finishDepotDownload(id, dest, usedQr, status == QProcess::NormalExit && code == 0);
          });
  connect(process, &QProcess::errorOccurred, this,
          [this, id, dest, usedQr](QProcess::ProcessError e) {
            if (e == QProcess::FailedToStart) finishDepotDownload(id, dest, usedQr, false);
          });
  setDownload(true, -1, QStringLiteral("Conectando con Steam…"));
  loginTimeout_.start();
  process->start(depotDownloaderBinary(), args);
}

// Never log this output: it carries the login challenge.
void RpcClient::readDepotOutput() {
  if (!depotProcess_) return;
  depotOutput_ += depotProcess_->readAll();
  // Only whole lines: a read can end in the middle of the QR art.
  const QString text =
      QString::fromUtf8(depotOutput_.left(depotOutput_.lastIndexOf('\n') + 1));
  if (!depotLoggedIn_ && text.contains(QLatin1String("licenses for account"))) {
    depotLoggedIn_ = true;
    loginTimeout_.stop();
    setSteamLoginUrl({});
    setDownload(true, -1, QStringLiteral("Bajando…"));
    emit signedInChanged();
    emit steamLoginApproved();
  }
  if (!depotLoggedIn_) {
    const QString url = decodeSteamQr(text);
    if (!url.isEmpty() && url != steamLoginUrl_) {
      loginQr_ = steamQrModules(text);
      setSteamLoginUrl(url);
      setDownload(true, -1, QStringLiteral("Escaneá el QR con Steam Mobile"));
      emit steamLoginRequired(url);
    }
  } else {
    static const QRegularExpression percentRe(
        QStringLiteral("^\\s*(\\d{1,3}(?:\\.\\d+)?)%"), QRegularExpression::MultilineOption);
    int percent = -1;
    auto it = percentRe.globalMatch(text);
    while (it.hasNext()) percent = qMin(99, int(it.next().captured(1).toDouble()));
    if (percent >= 0) setDownload(true, percent, QStringLiteral("Bajando… %1%").arg(percent));
  }
  if (depotOutput_.size() > 65536) depotOutput_ = depotOutput_.right(32768);
}

void RpcClient::finishDepotDownload(const QString &id, const QString &dest, bool usedQr,
                                    bool exitedOk) {
  if (!depotProcess_ || downloadId_ != id) return;
  readDepotOutput();
  depotProcess_->deleteLater();
  depotProcess_.clear();
  loginTimeout_.stop();
  const bool codeShown = !steamLoginUrl_.isEmpty();
  setSteamLoginUrl({});
  const QString output = QString::fromUtf8(depotOutput_);
  depotOutput_.clear();

  // An account without Wallpaper Engine would be reused for ever: forget it so
  // the next try offers a new QR.
  const bool notOwned = output.contains(QLatin1String("App 431960")) &&
                        output.contains(QLatin1String("is not available from this account"));
  if (notOwned) forgetSteamLogin();
  // Revoked or expired login: DepotDownloader has dropped it, ask for a new scan.
  if (!usedQr && output.contains(QLatin1String("Access token was rejected"))) {
    startDepotDownload(id, true);
    return;
  }
  if (exitedOk && installDownload(depotStagingDir(dest), dest)) {
    finishWorkshopInstall(id, true, {});
    return;
  }
  if (notOwned)
    emit steamLoginFailed(QStringLiteral("notowned"));
  else if (!depotLoggedIn_)
    emit steamLoginFailed(codeShown ? QStringLiteral("expired") : QStringLiteral("offline"));
  if (steamClientLoggedOn()) {
    startSteamClientWait(id);
    return;
  }
  finishWorkshopInstall(id, false,
                        QStringLiteral("DepotDownloader: %1").arg(depotError(output)));
}

void RpcClient::stopDepot() {
  loginTimeout_.stop();
  depotOutput_.clear();
  setSteamLoginUrl({});
  if (!depotProcess_) return;
  auto *process = depotProcess_.data();
  depotProcess_.clear();
  process->disconnect(this);
  process->kill();
  process->waitForFinished(2000);
  process->deleteLater();
}

void RpcClient::setDownload(bool active, int percent, const QString &label) {
  const int clamped = percent < 0 ? -1 : qBound(0, percent, 100);
  if (downloadActive_ == active && downloadPercent_ == clamped && downloadLabel_ == label) return;
  downloadActive_ = active;
  downloadPercent_ = clamped;
  downloadLabel_ = label;
  emit downloadChanged();
}

qint64 RpcClient::expectedDownloadBytes(const QString &id) const {
  for (const auto &value : workshopItems_) {
    const auto row = value.toMap();
    if (row.value(QStringLiteral("id")).toString() != id) continue;
    const qint64 size = row.value(QStringLiteral("fileSize")).toLongLong();
    if (size > 0) return size;
  }
  return 0;
}

void RpcClient::pollDownloadProgress() {
  const QString id = downloadId_;
  if (id.isEmpty() || !downloadActive_ || !workshopInstallBusy_) return;
  const QString installed = findInstalledWorkshopItem(id);
  if (!installed.isEmpty()) {
    finishWorkshopInstall(id, true, {});
    return;
  }
  const qint64 have = workshopBytesOnDisk(id);
  if (have > downloadLastBytes_) {
    downloadLastBytes_ = have;
    if (downloadWaitUntilMs_ > 0)
      downloadWaitUntilMs_ = QDateTime::currentMSecsSinceEpoch() + 45000;
  }
  const bool helperAlive =
      ugcProcess_ && ugcProcess_->state() != QProcess::NotRunning;
  if (helperAlive || workshopStagingBusy()) {
    downloadWaitUntilMs_ = QDateTime::currentMSecsSinceEpoch() + 5 * 60 * 1000;
  }
  if (downloadExpectedBytes_ > 0 && have > 0) {
    const int percent =
        qBound(5, static_cast<int>((have * 100) / downloadExpectedBytes_), 99);
    setDownload(true, percent,
                QStringLiteral("Steam · Manage Downloads  %1 MB")
                    .arg(have / (1024 * 1024)));
  } else if (have > 0) {
    setDownload(true, -1,
                QStringLiteral("Steam · Manage Downloads  %1 MB")
                    .arg(have / (1024 * 1024)));
  } else if (!helperAlive && downloadWaitUntilMs_ > 0) {
    const bool running = steamProcessRunning();
    const bool loggedOn = steamClientLoggedOn();
    QString label = QStringLiteral("Abrí la app de Steam");
    if (running && !loggedOn)
      label = QStringLiteral("Iniciá sesión en Steam (no en Altpaper Engine)");
    else if (loggedOn)
      label = QStringLiteral("Encolado en Steam · Manage Downloads");
    setDownload(true, -1, label);
    if (loggedOn) {
      const qint64 now = QDateTime::currentMSecsSinceEpoch();
      if (now - lastSteamPokeMs_ > 8000) {
        lastSteamPokeMs_ = now;
        openSteamForWorkshop();
      }
    }
  }
  if (downloadWaitUntilMs_ > 0 && QDateTime::currentMSecsSinceEpoch() > downloadWaitUntilMs_) {
    startSteamClientWait(id);
  }
}

void RpcClient::startSteamClientWait(const QString &id) {
  if (downloadWaitUntilMs_ > 0 && QDateTime::currentMSecsSinceEpoch() > downloadWaitUntilMs_) {
    const bool steamBusy =
        steamClientLoggedOn() &&
        (workshopStagingBusy() ||
         (ugcProcess_ && ugcProcess_->state() != QProcess::NotRunning));
    if (steamBusy) {
      downloadWaitUntilMs_ = QDateTime::currentMSecsSinceEpoch() + 5 * 60 * 1000;
      setDownload(true, -1, QStringLiteral("Encolado en Steam · Manage Downloads"));
      return;
    }
    finishWorkshopInstall(
        id, false,
        QStringLiteral("Steam no bajó el wallpaper. Dejá la app de Steam abierta "
                       "con la cuenta que tiene Wallpaper Engine."));
    return;
  }
  if (downloadWaitUntilMs_ == 0) {
    ensureWallpaperEngineVisibleToSteam();
    downloadWaitUntilMs_ = QDateTime::currentMSecsSinceEpoch() + 12 * 60 * 1000;
    downloadLastBytes_ = workshopBytesOnDisk(id);
    lastSteamPokeMs_ = QDateTime::currentMSecsSinceEpoch();
    if (steamClientLoggedOn()) openSteamForWorkshop();
  }
  const bool running = steamProcessRunning();
  const bool loggedOn = steamClientLoggedOn();
  if (!running)
    setToast(QStringLiteral("Abrí Steam. Altpaper Engine no pide usuario ni contraseña."));
  else if (!loggedOn)
    setToast(QStringLiteral("Iniciá sesión en Steam. Altpaper Engine no pide tu contraseña."));
  else
    setToast(QStringLiteral("Steam detectado — encolando en Manage Downloads…"));
  setDownload(true, -1,
              !running ? QStringLiteral("Abrí la app de Steam")
              : !loggedOn ? QStringLiteral("Iniciá sesión en Steam (no en Altpaper Engine)")
                          : QStringLiteral("Encolado en Steam · Manage Downloads"));
  downloadPoll_.start();
}

void RpcClient::openSteamForWorkshop() {
  if (downloadId_.isEmpty() || !steamClientLoggedOn()) return;
  startUgcDownload(downloadId_);
}

void RpcClient::stopUgcProcess() {
  if (!ugcProcess_) return;
  auto *process = ugcProcess_.data();
  ugcProcess_.clear();
  process->kill();
  process->deleteLater();
}

void RpcClient::startUgcDownload(const QString &id) {
  if (id.isEmpty()) return;
  if (ugcProcess_ && ugcProcess_->state() != QProcess::NotRunning) return;
  const QString helper = ensureUgcHelper();
  const QString python = QStandardPaths::findExecutable(QStringLiteral("python3"));
  if (helper.isEmpty() || python.isEmpty()) {
    QDesktopServices::openUrl(
        QUrl(QStringLiteral("steam://url/SubscribeToFile/%1").arg(id)));
    return;
  }
  const QString steamRoot =
      QDir::homePath() + QStringLiteral("/.local/share/Steam");
  auto *process = new QProcess(this);
  ugcProcess_ = process;
  QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
  env.insert(QStringLiteral("SteamAppId"), QStringLiteral("431960"));
  env.insert(QStringLiteral("SteamGameId"), QStringLiteral("431960"));
  env.insert(QStringLiteral("LD_LIBRARY_PATH"),
             steamRoot + QStringLiteral("/linux64:") + env.value(QStringLiteral("LD_LIBRARY_PATH")));
  process->setProcessEnvironment(env);
  process->setWorkingDirectory(QFileInfo(helper).absolutePath());
  process->setProcessChannelMode(QProcess::MergedChannels);
  connect(process, &QProcess::readyRead, this, [this, process] {
    const QString chunk = QString::fromUtf8(process->readAll());
    QRegularExpression bytesRe(QStringLiteral("BYTES (\\d+) (\\d+)"));
    const auto match = bytesRe.match(chunk);
    if (match.hasMatch()) {
      const qint64 have = match.captured(1).toLongLong();
      const qint64 total = match.captured(2).toLongLong();
      if (total > 0 && have >= 0) {
        const int percent = qBound(1, static_cast<int>((have * 100) / total), 99);
        setDownload(true, percent,
                    QStringLiteral("Steam · Manage Downloads  %1 MB")
                        .arg(have / (1024 * 1024)));
      } else {
        setDownload(true, -1, QStringLiteral("Encolado en Steam · Manage Downloads"));
      }
    } else if (chunk.contains(QStringLiteral("QUEUED"))) {
      setDownload(true, -1, QStringLiteral("Encolado en Steam · Manage Downloads"));
    }
  });
  connect(process, &QProcess::finished, this, [this, process, id](int code, QProcess::ExitStatus) {
    process->deleteLater();
    if (ugcProcess_ == process) ugcProcess_.clear();
    if (!workshopInstallBusy_ || downloadId_ != id) return;
    if (!findInstalledWorkshopItem(id).isEmpty() || code == 0) {
      if (!findInstalledWorkshopItem(id).isEmpty()) finishWorkshopInstall(id, true, {});
    }
  });
  process->start(python, {helper, QStringLiteral("--id"), id, QStringLiteral("--timeout"),
                          QStringLiteral("900")});
  if (!process->waitForStarted(8000)) {
    process->deleteLater();
    ugcProcess_.clear();
    QDesktopServices::openUrl(
        QUrl(QStringLiteral("steam://url/SubscribeToFile/%1").arg(id)));
  }
}

// Tag strings copied from declaredTags.readytouse_tags on the live browse page.
QVariantList RpcClient::workshopTagGroups() const {
  const auto group = [](const char *category, const QStringList &tags) {
    return QVariantMap{{"category", QString::fromLatin1(category)}, {"tags", tags}};
  };
  return {
      group("Type", {"Scene", "Video", "Application", "Web"}),
      group("Genre",
            {"Abstract", "Animal", "Anime", "Cartoon", "CGI", "Cyberpunk", "Fantasy", "Game",
             "Girls", "Guys", "Landscape", "Medieval", "Memes", "MMD", "Music", "Nature",
             "Pixel art", "Relaxing", "Retro", "Sci-Fi", "Sports", "Technology", "Television",
             "Vehicle", "Unspecified"}),
      group("Resolution", CatalogModel::resolutionTags()),
      group("Category", {"Wallpaper", "Preset", "Asset"}),
      group("Miscellaneous",
            {"Approved", "Audio responsive", "3D", "Customizable", "Puppet Warp", "HDR",
             "Media Integration", "User Shortcut", "Video Texture", "Asset Pack"})};
}

QVariantList RpcClient::workshopSortOptions() const {
  QVariantList options;
  for (const auto &[id, label] : workshopSorts) {
    QVariantMap option{{"id", QString::fromLatin1(id)}, {"label", QString::fromLatin1(label)}};
    if (QLatin1String(id) == QLatin1String("trend")) {
      QVariantList periods;
      for (const int days : trendPeriods) periods << days;
      option.insert("periods", periods);
    }
    options << option;
  }
  return options;
}

void RpcClient::searchWorkshop(const QString &query, int page, const QString &ratings,
                               const QStringList &tags, const QString &sort, int days) {
  ++workshopSearchGen_;
  const int gen = workshopSearchGen_;
  if (workshopBrowseReply_) {
    QNetworkReply *old = workshopBrowseReply_.data();
    workshopBrowseReply_.clear();
    old->disconnect();
    old->abort();
    old->deleteLater();
  }

  workshopRatings_ = parseWorkshopRatings(ratings);
  workshopPage_ = qMax(1, page);
  emit workshopPageChanged();
  workshopItems_.clear();
  emit workshopItemsChanged();
  setWorkshopError({});
  if (workshopRatings_.isEmpty()) {
    setWorkshopBusy(false);
    setWorkshopError(QStringLiteral("Activá al menos un filtro de contenido."));
    return;
  }
  setWorkshopBusy(true);

  QNetworkRequest request(
      workshopBrowseUrl(query, workshopPage_, workshopRatings_, tags, sort, days));
  request.setHeader(QNetworkRequest::UserAgentHeader, browserUserAgent());
  request.setRawHeader(QByteArrayLiteral("Accept"),
                       QByteArrayLiteral("text/html,application/xhtml+xml;q=0.9,*/*;q=0.8"));
  request.setRawHeader(QByteArrayLiteral("Accept-Language"), QByteArrayLiteral("en-US,en;q=0.9"));
  request.setAttribute(QNetworkRequest::RedirectPolicyAttribute,
                       QNetworkRequest::NoLessSafeRedirectPolicy);

  auto *reply = http_.get(request);
  workshopBrowseReply_ = reply;
  connect(reply, &QNetworkReply::finished, this, [this, reply, gen] {
    if (workshopBrowseReply_ == reply) workshopBrowseReply_.clear();
    reply->deleteLater();
    if (gen != workshopSearchGen_) return;
    if (reply->error() != QNetworkReply::NoError) {
      if (reply->error() == QNetworkReply::OperationCanceledError) return;
      setWorkshopBusy(false);
      setWorkshopError(QStringLiteral("Steam Community: %1").arg(reply->errorString()));
      return;
    }
    QJsonArray results;
    int pages = 1;
    if (!parseWorkshopBrowse(QString::fromUtf8(reply->readAll()), &results, &pages)) {
      setWorkshopBusy(false);
      setWorkshopError(QStringLiteral("Respuesta inválida de Steam."));
      return;
    }
    workshopPageCount_ = pages;
    // Past the end Steam serves its last page.
    workshopPage_ = qMin(workshopPage_, pages);
    emit workshopPageChanged();
    showWorkshopResults(results);
  });
}

void RpcClient::showWorkshopResults(const QJsonArray &results) {
  setWorkshopBusy(false);
  QVariantList rows;
  for (const auto &value : results) {
    const auto object = value.toObject();
    const auto id = object.value(QStringLiteral("publishedfileid")).toVariant().toString();
    if (id.isEmpty()) continue;
    QString type = QStringLiteral("static");
    const auto tagArray = object.value(QStringLiteral("tags")).toArray();
    const QString rating = ratingFromTagList(tagArray);
    const QStringList tags = tagNames(tagArray);
    for (const auto &tag : tags) {
      const QString lower = tag.toLower();
      if (lower == QLatin1String("scene") || lower == QLatin1String("video") ||
          lower == QLatin1String("web"))
        type = lower;
    }
    if (!workshopRatings_.contains(rating)) continue;
    QVariantMap row;
    row.insert(QStringLiteral("id"), id);
    row.insert(QStringLiteral("title"), object.value(QStringLiteral("title")).toString(id));
    row.insert(QStringLiteral("preview"),
               object.value(QStringLiteral("preview_url")).toString());
    row.insert(QStringLiteral("type"), type);
    row.insert(QStringLiteral("rating"), rating);
    row.insert(QStringLiteral("tags"), tags);
    row.insert(QStringLiteral("fileSize"),
               object.value(QStringLiteral("file_size")).toVariant().toLongLong());
    row.insert(QStringLiteral("installed"),
               !findInstalledWorkshopItem(id).isEmpty() ||
                   !catalog_.itemById(QStringLiteral("steam:") + id).isEmpty());
    rows.append(row);
  }
  if (rows.isEmpty()) {
    setWorkshopError(results.isEmpty()
                         ? QStringLiteral("Sin resultados en esta página.")
                         : QStringLiteral("Sin resultados con esos filtros en esta página."));
    return;
  }
  workshopItems_ = rows;
  emit workshopItemsChanged();
}

void RpcClient::connectDaemon() {
  if (socket_.state() == QLocalSocket::ConnectedState ||
      socket_.state() == QLocalSocket::ConnectingState) {
    return;
  }
  const auto path = socketPath();
  if (path.isEmpty()) {
    setStatusLine(QStringLiteral("XDG_RUNTIME_DIR no está definido"));
    return;
  }
  socket_.connectToServer(path);
}

void RpcClient::disconnectDaemon(const QString &reason) {
  pending_.clear();
  bootstrapping_ = false;
  setApplying(false);
  statusPoll_.stop();
  if (socket_.state() != QLocalSocket::UnconnectedState) {
    socket_.abort();
  }
  setOnline(false, reason.isEmpty() ? QStringLiteral("Sin daemon") : reason);
  // The page cannot rely on seeing offline: a quick reconnect hides it.
  for (const int token : std::exchange(pageCalls_, {})) {
    emit daemonReply(token, {}, 0, QStringLiteral("altpaperd no está conectado"));
  }
}

void RpcClient::send(const QString &method, const QJsonObject &params, Reply reply) {
  if (socket_.state() != QLocalSocket::ConnectedState) {
    if (reply) reply({}, QStringLiteral("altpaperd no está conectado"));
    return;
  }
  const qint64 id = nextId_++;
  if (reply) pending_.insert(id, std::move(reply));
  QJsonObject request{{"jsonrpc", "2.0"}, {"id", id}, {"method", method}};
  if (!params.isEmpty()) request.insert("params", params);
  socket_.write(QJsonDocument(request).toJson(QJsonDocument::Compact) + '\n');
}

void RpcClient::flushLines() {
  buffer_ += socket_.readAll();
  while (true) {
    const auto newline = buffer_.indexOf('\n');
    if (newline < 0) break;
    const auto line = buffer_.left(newline);
    buffer_.remove(0, newline + 1);
    if (line.trimmed().isEmpty()) continue;
    QJsonParseError parseError;
    const auto document = QJsonDocument::fromJson(line, &parseError);
    if (parseError.error != QJsonParseError::NoError || !document.isObject()) continue;
    handleObject(document.object());
  }
}

void RpcClient::handleObject(const QJsonObject &object) {
  if (object.contains("id") && pending_.contains(object.value("id").toInteger())) {
    const auto id = object.value("id").toInteger();
    const auto reply = pending_.take(id);
    if (object.contains("error")) {
      const auto error = object.value("error").toObject();
      lastErrorCode_ = error.value("code").toInt();
      reply({}, error.value("message").toString());
      lastErrorCode_ = 0;
      return;
    }
    reply(object.value("result"), {});
    return;
  }
  const auto method = object.value("method").toString();
  if (method == "catalog.changed") {
    send("catalog.list", {}, [this](const QJsonValue &result, const QString &) {
      if (!result.isArray()) return;
      catalog_.setItems(result.toArray());
      fetchCatalogTags();
    });
  } else if (method.startsWith(QLatin1String("wallpaper."))) {
    send("status.get", {}, [this](const QJsonValue &result, const QString &) {
      if (!result.isObject()) return;
      const auto renderers = result.toObject().value("renderers").toArray();
      setStatusLine(QStringLiteral("%1 renderer(s) activos").arg(renderers.size()));
    });
    send("monitor.list", {}, [this](const QJsonValue &result, const QString &) {
      fillMonitors(result, &monitors_, &monitorNames_);
      emit monitorsChanged();
    });
  }
}

void RpcClient::bootstrap() {
  if (bootstrapping_) return;
  bootstrapping_ = true;
  send("events.subscribe", {}, {});
  send("catalog.list", {}, [this](const QJsonValue &result, const QString &error) {
    bootstrapping_ = false;
    if (!error.isEmpty()) {
      setToast(error);
      return;
    }
    const auto items = result.toArray();
    catalog_.setItems(items);
    fetchCatalogTags();
    if (selectedId_.isEmpty() && !items.isEmpty())
      setSelectedId(items.first().toObject().value("id").toString());
  });
  send("monitor.list", {}, [this](const QJsonValue &result, const QString &) {
    fillMonitors(result, &monitors_, &monitorNames_);
    emit monitorsChanged();
    if (selectedOutput_.isEmpty() && !monitorNames_.isEmpty())
      setSelectedOutput(monitorNames_.first());
  });
  send("settings.get", {}, [this](const QJsonValue &result, const QString &) {
    if (!result.isObject()) return;
    const auto object = result.toObject();
    QStringList favorites;
    for (const auto &value : object.value("favorites").toArray()) {
      favorites << value.toString();
    }
    catalog_.setFavorites(favorites);
    const int volume = qBound(0, qRound(object.value("defaultVolume").toDouble() * 100.0), 100);
    if (volumePercent_ != volume) {
      volumePercent_ = volume;
      emit volumePercentChanged();
    }
    const int fps = qBound(1, object.value("fpsCap").toInt(60), 60);
    if (fpsCap_ != fps) {
      fpsCap_ = fps;
      emit fpsCapChanged();
    }
    const QString mode = object.value("gamingMode").toString(QStringLiteral("auto"));
    if (!mode.isEmpty() && gamingMode_ != mode) {
      gamingMode_ = mode;
      emit gamingModeChanged();
    }
    QStringList blacklist;
    for (const auto &value : object.value("gamingBlacklist").toArray()) {
      const QString pattern = value.toString().trimmed().toLower();
      if (pattern.size() >= 2 && pattern.size() <= 128 && !blacklist.contains(pattern)) {
        blacklist << pattern;
      }
      if (blacklist.size() >= 64) break;
    }
    if (gamingBlacklist_ != blacklist) {
      gamingBlacklist_ = blacklist;
      emit gamingBlacklistChanged();
    }
  });
  send("status.get", {}, [this](const QJsonValue &result, const QString &) {
    if (!result.isObject()) return;
    const auto catalog = result.toObject().value("catalog").toObject();
    setStatusLine(QStringLiteral("%1 wallpapers · daemon listo")
                      .arg(catalog.value("items").toInt()));
  });
}

void RpcClient::setOnline(bool online, const QString &line) {
  if (online_ != online) {
    online_ = online;
    emit onlineChanged();
  }
  setStatusLine(line);
}

void RpcClient::setToast(const QString &message) {
  if (toast_ == message) return;
  toast_ = message;
  emit toastChanged();
}

void RpcClient::setStatusLine(const QString &line) {
  if (statusLine_ == line) return;
  statusLine_ = line;
  emit statusLineChanged();
}

void RpcClient::setApplying(bool applying) {
  if (applying_ == applying) return;
  applying_ = applying;
  emit applyingChanged();
}
