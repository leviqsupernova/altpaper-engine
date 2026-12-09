#pragma once

#include <QAbstractListModel>
#include <QHash>
#include <QJsonArray>
#include <QJsonObject>
#include <QSet>
#include <QStringList>
#include <QVariantList>
#include <QVariantMap>

class CatalogModel : public QAbstractListModel {
  Q_OBJECT
  Q_PROPERTY(int count READ rowCount NOTIFY countChanged)

 public:
  enum Roles {
    IdRole = Qt::UserRole + 1,
    TitleRole,
    TypeRole,
    PreviewRole,
    FavoriteRole
  };

  explicit CatalogModel(QObject *parent = nullptr);

  int rowCount(const QModelIndex &parent = QModelIndex()) const override;
  QVariant data(const QModelIndex &index, int role) const override;
  QHash<int, QByteArray> roleNames() const override;

  void setItems(const QJsonArray &items);
  void setFavorites(const QStringList &favorites);
  void setFilter(const QString &filter);
  void setTypeFilter(const QString &type);
  void setTagFilter(const QStringList &tags);
  void setResolutionFilter(const QString &resolution);
  void setSortMode(const QString &mode);  // "", "name", "type" or "recent"

  // Workshop tags of Steam items, kept on disk so filtering works offline.
  void loadTagCache(const QString &path);
  QStringList idsMissingTags() const;
  void addWorkshopTags(const QStringList &requested, const QJsonArray &details);
  static QStringList resolutionTags();

  QJsonObject itemById(const QString &id) const;
  QVariantList allItems() const;
  QVariantList visibleItems() const;

 signals:
  void countChanged();

 private:
  void rebuild();
  QStringList tagsOf(const QJsonObject &item) const;
  QVariantMap rowOf(const QJsonObject &item) const;

  QJsonArray all_;
  QJsonArray visible_;
  QSet<QString> favorites_;
  QString filter_;
  QString typeFilter_;
  QStringList tagFilter_;
  QString resolutionFilter_;
  QString sortMode_;
  QString tagCachePath_;
  QHash<QString, QStringList> workshopTags_;  // by Workshop id
  QHash<QString, qint64> addedAt_;            // by catalog id
};
