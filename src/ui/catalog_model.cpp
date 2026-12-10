#include "catalog_model.h"

#include <algorithm>

#include <QDateTime>
#include <QDir>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QRegularExpression>
#include <QSaveFile>
#include <QStringList>
#include <QVariantList>
#include <QVariantMap>

namespace {

// "123" for "steam:123" or for a folder .../workshop/content/431960/123 (downloads
// without a Steam library are listed as custom items), empty for anything else.
QString workshopId(const QJsonObject &item) {
  const QString id = item.value("id").toString();
  if (id.startsWith(QLatin1String("steam:"))) return id.mid(6);
  static const QRegularExpression folder(
      QStringLiteral("/workshop/content/431960/(\\d+)$"));
  return folder.match(item.value("root").toString()).captured(1);
}

}  // namespace

QStringList tagNames(const QJsonArray &tags) {
  QStringList names;
  for (const auto &tag : tags) {
    const QString name = tag.toObject().value("tag").toString();
    if (!name.isEmpty()) names << name;
  }
  return names;
}

CatalogModel::CatalogModel(QObject *parent) : QAbstractListModel(parent) {}

int CatalogModel::rowCount(const QModelIndex &parent) const {
  return parent.isValid() ? 0 : visible_.size();
}

QVariant CatalogModel::data(const QModelIndex &index, int role) const {
  if (!index.isValid() || index.row() < 0 || index.row() >= visible_.size()) {
    return {};
  }
  const auto item = visible_.at(index.row()).toObject();
  switch (role) {
    case IdRole:
      return item.value("id").toString();
    case TitleRole:
      return item.value("title").toString();
    case TypeRole:
      return item.value("type").toString();
    case PreviewRole:
      return item.value("preview").toString();
    case FavoriteRole:
      return favorites_.contains(item.value("id").toString());
    default:
      return {};
  }
}

QHash<int, QByteArray> CatalogModel::roleNames() const {
  return {{IdRole, "itemId"},
          {TitleRole, "title"},
          {TypeRole, "type"},
          {PreviewRole, "preview"},
          {FavoriteRole, "favorite"}};
}

void CatalogModel::setItems(const QJsonArray &items) {
  all_ = items;
  addedAt_.clear();
  for (const auto &value : all_) {
    const auto item = value.toObject();
    QString path = item.value("root").toString();
    // Loose videos share their custom folder as root: date those by the file.
    const QString file = item.value("file").toString();
    if (!file.isEmpty() && !QFileInfo::exists(path + QStringLiteral("/project.json"))) path = file;
    if (path.isEmpty()) continue;
    const QFileInfo info(path);
    QDateTime when = info.birthTime();
    if (!when.isValid()) when = info.lastModified();
    if (when.isValid()) addedAt_.insert(item.value("id").toString(), when.toMSecsSinceEpoch());
  }
  rebuild();
}

void CatalogModel::setFavorites(const QStringList &favorites) {
  favorites_ = QSet<QString>(favorites.begin(), favorites.end());
  if (!visible_.isEmpty()) {
    emit dataChanged(index(0), index(visible_.size() - 1), {FavoriteRole});
  }
}

void CatalogModel::setFilter(const QString &filter) {
  if (filter_ == filter) return;
  filter_ = filter;
  rebuild();
}

void CatalogModel::setTypeFilter(const QString &type) {
  if (typeFilter_ == type) return;
  typeFilter_ = type;
  rebuild();
}

void CatalogModel::setTagFilter(const QStringList &tags) {
  if (tagFilter_ == tags) return;
  tagFilter_ = tags;
  rebuild();
}

void CatalogModel::setResolutionFilter(const QString &resolution) {
  if (resolutionFilter_ == resolution) return;
  resolutionFilter_ = resolution;
  rebuild();
}

void CatalogModel::setSortMode(const QString &mode) {
  if (sortMode_ == mode) return;
  sortMode_ = mode;
  rebuild();
}

void CatalogModel::loadTagCache(const QString &path) {
  tagCachePath_ = path;
  QFile file(path);
  if (!file.open(QIODevice::ReadOnly)) return;
  const auto cache = QJsonDocument::fromJson(file.readAll()).object();
  for (auto it = cache.begin(); it != cache.end(); ++it) {
    QStringList tags;
    for (const auto &tag : it.value().toArray()) tags << tag.toString();
    workshopTags_.insert(it.key(), tags);
  }
  rebuild();
}

QStringList CatalogModel::idsMissingTags() const {
  QStringList ids;
  for (const auto &value : all_) {
    const QString id = workshopId(value.toObject());
    if (!id.isEmpty() && !workshopTags_.contains(id)) ids << id;
  }
  return ids;
}

// `details` is GetPublishedFileDetails output.  Result 9 (removed) is final; any
// other id without tags is skipped for this run only and asked again next time.
void CatalogModel::addWorkshopTags(const QStringList &requested, const QJsonArray &details) {
  if (details.isEmpty()) return;
  for (const auto &id : requested) {
    workshopTags_.insert(id, {});
    retryNextRun_.insert(id);
  }
  for (const auto &value : details) {
    const auto detail = value.toObject();
    const QStringList tags = tagNames(detail.value("tags").toArray());
    const QString id = detail.value("publishedfileid").toVariant().toString();
    const int result = detail.value("result").toInt();
    if (id.isEmpty() || (result != 1 && result != 9)) continue;
    workshopTags_.insert(id, tags);
    retryNextRun_.remove(id);
  }
  if (!tagCachePath_.isEmpty()) {
    QJsonObject cache;
    for (auto it = workshopTags_.cbegin(); it != workshopTags_.cend(); ++it) {
      if (!retryNextRun_.contains(it.key()))
        cache.insert(it.key(), QJsonArray::fromStringList(it.value()));
    }
    QDir().mkpath(QFileInfo(tagCachePath_).absolutePath());
    QSaveFile file(tagCachePath_);
    if (file.open(QIODevice::WriteOnly)) {
      file.write(QJsonDocument(cache).toJson(QJsonDocument::Compact));
      file.commit();
    }
  }
  rebuild();
}

QStringList CatalogModel::resolutionTags() {
  static const QStringList tags{"Standard Definition", "1280 x 720", "1366 x 768", "1920 x 1080", "2560 x 1440",
          "3840 x 2160", "Ultrawide Standard Definition", "Ultrawide 2560 x 1080",
          "Ultrawide 3440 x 1440", "Dual Standard Definition", "Dual 3840 x 1080",
          "Dual 5120 x 1440", "Dual 7680 x 2160", "Triple Standard Definition",
          "Triple 4096 x 768", "Triple 5760 x 1080", "Triple 7680 x 1440",
          "Triple 11520 x 2160", "Portrait Standard Definition", "Portrait 720 x 1280",
          "Portrait 1080 x 1920", "Portrait 1440 x 2560", "Portrait 2160 x 3840",
          "Other resolution", "Dynamic resolution"};
  return tags;
}

QJsonObject CatalogModel::itemById(const QString &id) const {
  for (const auto &value : all_) {
    const auto item = value.toObject();
    if (item.value("id").toString() == id) return item;
  }
  return {};
}

// project.json tags plus the Workshop ones, without case-insensitive repeats.
QStringList CatalogModel::tagsOf(const QJsonObject &item) const {
  QStringList tags;
  for (const auto &tag : item.value("tags").toArray()) {
    if (tag.isString()) tags << tag.toString();
  }
  for (const auto &tag : workshopTags_.value(workshopId(item))) {
    if (!tags.contains(tag, Qt::CaseInsensitive)) tags << tag;
  }
  return tags;
}

QVariantMap CatalogModel::rowOf(const QJsonObject &item) const {
  const auto id = item.value("id").toString();
  const QStringList tags = tagsOf(item);
  QString resolution;
  for (const auto &known : resolutionTags()) {
    if (tags.contains(known, Qt::CaseInsensitive)) {
      resolution = known;
      break;
    }
  }
  return {{"id", id},
          {"title", item.value("title").toString()},
          {"type", item.value("type").toString()},
          {"preview", item.value("preview").toString()},
          {"favorite", favorites_.contains(id)},
          {"tags", tags},
          {"resolution", resolution},
          {"addedAt", addedAt_.value(id)},
          // Workshop presets: the parent item, and whether it is not installed.
          {"dependency", item.value("dependency").toString()},
          {"missingDependency", item.value("missingDependency").toBool()}};
}

QVariantList CatalogModel::allItems() const {
  QVariantList rows;
  for (const auto &value : all_) rows.append(rowOf(value.toObject()));
  return rows;
}

QVariantList CatalogModel::visibleItems() const {
  QVariantList rows;
  for (const auto &value : visible_) rows.append(rowOf(value.toObject()));
  return rows;
}

void CatalogModel::rebuild() {
  QList<QJsonObject> matches;
  const auto needle = filter_.trimmed().toLower();
  for (const auto &value : all_) {
    const auto item = value.toObject();
    const auto type = item.value("type").toString();
    const QStringList tags = tagsOf(item);
    if (!needle.isEmpty()) {
      const QString haystack = item.value("title").toString() + QLatin1Char(' ') +
                               item.value("id").toString() + QLatin1Char(' ') + type +
                               QLatin1Char(' ') + tags.join(QLatin1Char(' '));
      if (!haystack.toLower().contains(needle)) continue;
    }
    if (!typeFilter_.isEmpty() && type.compare(typeFilter_, Qt::CaseInsensitive) != 0) continue;
    if (!resolutionFilter_.isEmpty() && !tags.contains(resolutionFilter_, Qt::CaseInsensitive))
      continue;
    if (!std::all_of(tagFilter_.cbegin(), tagFilter_.cend(), [&tags](const QString &tag) {
          return tags.contains(tag, Qt::CaseInsensitive);
        }))
      continue;
    matches.append(item);
  }
  const auto byTitle = [](const QJsonObject &a, const QJsonObject &b) {
    return a.value("title").toString().compare(b.value("title").toString(), Qt::CaseInsensitive) <
           0;
  };
  if (sortMode_ == QLatin1String("name")) {
    std::stable_sort(matches.begin(), matches.end(), byTitle);
  } else if (sortMode_ == QLatin1String("type")) {
    std::stable_sort(matches.begin(), matches.end(),
                     [&byTitle](const QJsonObject &a, const QJsonObject &b) {
                       const auto left = a.value("type").toString();
                       const auto right = b.value("type").toString();
                       return left == right ? byTitle(a, b) : left < right;
                     });
  } else if (sortMode_ == QLatin1String("recent")) {
    std::stable_sort(matches.begin(), matches.end(),
                     [this](const QJsonObject &a, const QJsonObject &b) {
                       return addedAt_.value(a.value("id").toString()) >
                              addedAt_.value(b.value("id").toString());
                     });
  } else {  // daemon order, favourites first
    std::stable_partition(matches.begin(), matches.end(), [this](const QJsonObject &item) {
      return favorites_.contains(item.value("id").toString());
    });
  }
  QJsonArray next;
  for (const auto &item : matches) next.append(item);
  beginResetModel();
  visible_ = next;
  endResetModel();
  emit countChanged();
}
