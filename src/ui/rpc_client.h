#pragma once

#include "catalog_model.h"

#include <QHash>
#include <QJsonArray>
#include <QJsonObject>
#include <QJsonValue>
#include <QLocalSocket>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QObject>
#include <QPointer>
#include <QSet>
#include <QStringList>
#include <QTimer>
#include <QUrl>
#include <QVariant>
#include <QVariantList>
#include <QVariantMap>
#include <functional>

class QProcess;

// Workshop browse page helpers (free so the tests can call them offline).
QUrl workshopBrowseUrl(const QString &query, int page, const QSet<QString> &ratings,
                       const QStringList &tags, const QString &sort, int days);
bool parseWorkshopBrowse(const QString &html, QJsonArray *results, int *totalPages);
// DepotDownloader helpers: the login challenge in its QR art, and the account
// name in its account.config.  Both return an empty string when there is none.
QString decodeSteamQr(const QString &output);
// The QR's module rows ('1' dark, '0' light) so the page can redraw it; empty
// when there is no complete QR.
QStringList steamQrModules(const QString &output);

// Whether a /proc/<pid>/cmdline is a running Steam client.
bool isSteamCommandLine(const QByteArray &cmdline);
QString steamAccountFromConfig(const QByteArray &config);

class RpcClient : public QObject {
  Q_OBJECT
  Q_PROPERTY(bool online READ online NOTIFY onlineChanged)
  Q_PROPERTY(bool applying READ applying NOTIFY applyingChanged)
  Q_PROPERTY(QString statusLine READ statusLine NOTIFY statusLineChanged)
  Q_PROPERTY(QString toast READ toast NOTIFY toastChanged)
  Q_PROPERTY(QString filter READ filter WRITE setFilter NOTIFY filterChanged)
  Q_PROPERTY(QString typeFilter READ typeFilter WRITE setTypeFilter NOTIFY filterChanged)
  Q_PROPERTY(QStringList tagFilter READ tagFilter WRITE setTagFilter NOTIFY filterChanged)
  Q_PROPERTY(QString resolutionFilter READ resolutionFilter WRITE setResolutionFilter NOTIFY
                 filterChanged)
  Q_PROPERTY(QString sortMode READ sortMode WRITE setSortMode NOTIFY filterChanged)
  Q_PROPERTY(QString selectedId READ selectedId WRITE setSelectedId NOTIFY selectedIdChanged)
  Q_PROPERTY(QString selectedOutput READ selectedOutput WRITE setSelectedOutput NOTIFY
                 selectedOutputChanged)
  Q_PROPERTY(QVariantList monitors READ monitors NOTIFY monitorsChanged)
  Q_PROPERTY(QStringList monitorNames READ monitorNames NOTIFY monitorsChanged)
  Q_PROPERTY(CatalogModel *catalog READ catalog CONSTANT)
  Q_PROPERTY(int volumePercent READ volumePercent WRITE setVolumePercent NOTIFY volumePercentChanged)
  Q_PROPERTY(int fpsCap READ fpsCap WRITE setFpsCap NOTIFY fpsCapChanged)
  Q_PROPERTY(QString measuredFps READ measuredFps NOTIFY measuredFpsChanged)
  Q_PROPERTY(QVariantList liveRenderers READ liveRenderers NOTIFY liveRenderersChanged)
  Q_PROPERTY(bool gamingActive READ gamingActive NOTIFY gamingActiveChanged)
  Q_PROPERTY(QString gamingMode READ gamingMode NOTIFY gamingModeChanged)
  Q_PROPERTY(QStringList gamingBlacklist READ gamingBlacklist NOTIFY gamingBlacklistChanged)
  Q_PROPERTY(bool workshopBusy READ workshopBusy NOTIFY workshopBusyChanged)
  Q_PROPERTY(QString workshopError READ workshopError NOTIFY workshopErrorChanged)
  Q_PROPERTY(QVariantList workshopItems READ workshopItems NOTIFY workshopItemsChanged)
  Q_PROPERTY(int workshopPage READ workshopPage NOTIFY workshopPageChanged)
  Q_PROPERTY(int workshopPageCount READ workshopPageCount NOTIFY workshopPageChanged)
  Q_PROPERTY(QVariantList workshopTagGroups READ workshopTagGroups CONSTANT)
  Q_PROPERTY(QVariantList workshopSortOptions READ workshopSortOptions CONSTANT)
  Q_PROPERTY(bool downloadActive READ downloadActive NOTIFY downloadChanged)
  Q_PROPERTY(int downloadPercent READ downloadPercent NOTIFY downloadChanged)
  Q_PROPERTY(QString downloadLabel READ downloadLabel NOTIFY downloadChanged)
  Q_PROPERTY(QString steamLoginUrl READ steamLoginUrl NOTIFY steamLoginUrlChanged)
  Q_PROPERTY(QStringList steamLoginQr READ steamLoginQr NOTIFY steamLoginUrlChanged)
  Q_PROPERTY(bool signedIn READ signedIn NOTIFY signedInChanged)

  public:
   explicit RpcClient(QObject *parent = nullptr);
   ~RpcClient() override;

  bool online() const { return online_; }
  // For tests; the page cannot reach it.
  void setPageCallTimeout(int ms) { pageCallTimeoutMs_ = ms; }
  bool applying() const { return applying_; }
  QString statusLine() const { return statusLine_; }
  QString toast() const { return toast_; }
  QString filter() const { return catalog_.filter(); }
  QString typeFilter() const { return catalog_.typeFilter(); }
  QStringList tagFilter() const { return catalog_.tagFilter(); }
  QString resolutionFilter() const { return catalog_.resolutionFilter(); }
  QString sortMode() const { return catalog_.sortMode(); }
  QString selectedId() const { return selectedId_; }
  QString selectedOutput() const { return selectedOutput_; }
  QVariantList monitors() const { return monitors_; }
  QStringList monitorNames() const { return monitorNames_; }
  CatalogModel *catalog() { return &catalog_; }
  int volumePercent() const { return volumePercent_; }
  int fpsCap() const { return fpsCap_; }
  QString measuredFps() const { return measuredFps_; }
  QVariantList liveRenderers() const { return liveRenderers_; }
  bool gamingActive() const { return gamingActive_; }
  QString gamingMode() const { return gamingMode_; }
  QStringList gamingBlacklist() const { return gamingBlacklist_; }
  bool workshopBusy() const { return workshopBusy_; }
  QString workshopError() const { return workshopError_; }
  QVariantList workshopItems() const { return workshopItems_; }
  int workshopPage() const { return workshopPage_; }
  int workshopPageCount() const { return workshopPageCount_; }
  QVariantList workshopTagGroups() const;
  QVariantList workshopSortOptions() const;
  bool downloadActive() const { return downloadActive_; }
  int downloadPercent() const { return downloadPercent_; }
  QString downloadLabel() const { return downloadLabel_; }
  QString steamLoginUrl() const { return steamLoginUrl_; }
  QStringList steamLoginQr() const { return steamLoginUrl_.isEmpty() ? QStringList() : loginQr_; }
  bool signedIn() const;  // a Steam login is remembered on this computer

  void setFilter(const QString &filter);
  void setTypeFilter(const QString &type);
  void setTagFilter(const QStringList &tags);
  void setResolutionFilter(const QString &resolution);
  void setSortMode(const QString &mode);
  void setSelectedId(const QString &id);
  void setSelectedOutput(const QString &output);
  void setVolumePercent(int percent);
  void setFpsCap(int fps);

  Q_INVOKABLE void applySelected();
  Q_INVOKABLE void stopSelected();
  Q_INVOKABLE void refreshCatalog();
  Q_INVOKABLE void dismissToast();
  Q_INVOKABLE QVariantList catalogItems() const;
  Q_INVOKABLE QVariantList visibleCatalogItems() const;
  Q_INVOKABLE QVariantMap itemProperties(const QString &id) const;
  Q_INVOKABLE void applyWallpaper(const QString &id, const QString &output);
  Q_INVOKABLE void stopWallpaper(const QString &output);
  Q_INVOKABLE void setGamingMode(const QString &mode);
  Q_INVOKABLE void setGamingBlacklist(const QStringList &patterns);
  Q_INVOKABLE void setWallpaperProperties(const QString &id, const QVariantMap &values);
  Q_INVOKABLE void setWallpaperProperty(const QString &id, const QString &key,
                                        const QVariant &value);
  Q_INVOKABLE QVariantList wallpaperPropertyRows(const QString &id) const;
  Q_INVOKABLE void openExternal(const QString &url);
  Q_INVOKABLE void searchWorkshop(const QString &query, int page, const QString &ratings,
                                  const QStringList &tags = {}, const QString &sort = {},
                                  int days = 7);
  Q_INVOKABLE void subscribeWorkshop(const QString &publishedFileId);
  Q_INVOKABLE void cancelDownload();
  Q_INVOKABLE void signOut();
  Q_INVOKABLE void reconnect() { connectDaemon(); }
  // A daemon method the page may use, answered by daemonReply(token, ...);
  // `code` is the JSON-RPC error code, -32601 when the daemon lacks the method.
  Q_INVOKABLE void daemonCall(int token, const QString &method, const QVariantMap &params);
  // Property values as the wallpaper's author shipped them (project.json).
  Q_INVOKABLE QVariantMap authorDefaults(const QString &id) const;
  // Native file or folder picker, answered by pathChosen(token, path).
  Q_INVOKABLE void choosePath(int token, bool directory);

 signals:
  void onlineChanged();
  void applyingChanged();
  void statusLineChanged();
  void toastChanged();
  void filterChanged();
  void selectedIdChanged();
  void selectedOutputChanged();
  void monitorsChanged();
  void volumePercentChanged();
  void fpsCapChanged();
  void measuredFpsChanged();
  void liveRenderersChanged();
  void gamingActiveChanged();
  void gamingModeChanged();
  void gamingBlacklistChanged();
  void catalogChanged();
  void workshopBusyChanged();
  void workshopErrorChanged();
  void workshopItemsChanged();
  void workshopPageChanged();
  void downloadChanged();
  void steamLoginUrlChanged();
  // Show `url` as a QR code for the Steam Mobile app.  Sent again whenever Steam
  // rotates it; the download continues by itself once the phone approves.
  void steamLoginRequired(const QString &url);
  void downloadSucceeded(const QString &id);
  void downloadFailed(const QString &id, const QString &error);
  void signedInChanged();
  // The daemon refused a settings.set made through a property or setter.
  void settingsRejected(const QString &error);
  void steamLoginApproved();
  // "expired", "notowned" or "offline"; sent before the matching downloadFailed.
  void steamLoginFailed(const QString &kind);
  void daemonReply(int token, const QVariant &result, int code, const QString &error);
  void pathChosen(int token, const QString &path);

 private:
  using Reply = std::function<void(const QJsonValue &result, const QString &error)>;

  void connectDaemon();
  void disconnectDaemon(const QString &reason);
  void send(const QString &method, const QJsonObject &params, Reply reply);
  void flushLines();
  void handleObject(const QJsonObject &object);
  void bootstrap();
  void setOnline(bool online, const QString &line);
  void setToast(const QString &message);
  void setStatusLine(const QString &line);
  void setApplying(bool applying);
  void pushSettings();
  void pollStatus();
  void setWorkshopBusy(bool busy);
  void setWorkshopError(const QString &error);
  void showWorkshopResults(const QJsonArray &results);
  void startDepotDownload(const QString &id, bool forceQr);
  void readDepotOutput();
  void finishDepotDownload(const QString &id, const QString &dest, bool usedQr, bool exitedOk);
  void stopDepot();
  void forgetSteamLogin();
  void setSteamLoginUrl(const QString &url);
  void openSteamForWorkshop();
  void startUgcDownload(const QString &id);
  void stopUgcProcess();
  // `id` by value: callers pass downloadId_, which this clears.
  void finishWorkshopInstall(QString id, bool ok, const QString &detail);
  void setDownload(bool active, int percent, const QString &label);
  void pollDownloadProgress();
  void startSteamClientWait(const QString &id);
  void fetchDownloadSize(const QString &id);
  void fetchCatalogTags();
  QNetworkReply *requestFileDetails(const QStringList &ids);
  qint64 expectedDownloadBytes(const QString &id) const;

  CatalogModel catalog_;
  QLocalSocket socket_;
  QTimer reconnect_;
  QTimer settingsDebounce_;
  QTimer statusPoll_;
  QByteArray buffer_;
  QHash<qint64, Reply> pending_;
  QSet<int> pageCalls_;  // daemonCall tokens still unanswered
  // wallpaper.apply can wait about 25 s on D-Bus to Plasma.
  int pageCallTimeoutMs_ = 45000;
  qint64 nextId_ = 1;
  bool online_ = false;
  bool applying_ = false;
  bool bootstrapping_ = false;
  QString statusLine_ = QStringLiteral("Buscando anis-paperd…");
  QString toast_;
  QString selectedId_;
  QString selectedOutput_;
  QVariantList monitors_;
  QStringList monitorNames_;
  int volumePercent_ = 0;
  int fpsCap_ = 60;
  QString measuredFps_ = QStringLiteral("— fps");
  QVariantList liveRenderers_;
  bool gamingActive_ = false;
  QString gamingMode_ = QStringLiteral("auto");
  QStringList gamingBlacklist_;
  QNetworkAccessManager http_;
  bool workshopBusy_ = false;
  QString workshopError_;
  QVariantList workshopItems_;
  int workshopPage_ = 1;
  int workshopPageCount_ = 1;
  int workshopSearchGen_ = 0;
  QPointer<QNetworkReply> workshopBrowseReply_;
  QPointer<QNetworkReply> tagsReply_;
  bool workshopInstallBusy_ = false;
  QSet<QString> workshopRatings_{QStringLiteral("everyone"), QStringLiteral("questionable")};
  bool downloadActive_ = false;
  int downloadPercent_ = 0;
  QString downloadLabel_;
  QString downloadId_;
  qint64 downloadExpectedBytes_ = 0;
  qint64 downloadWaitUntilMs_ = 0;
  qint64 downloadLastBytes_ = 0;
  QTimer downloadPoll_;
  QPointer<QProcess> depotProcess_;
  QByteArray depotOutput_;  // memory only: it holds the login challenge
  bool depotLoggedIn_ = false;
  QString steamLoginUrl_;
  QStringList loginQr_;
  int lastErrorCode_ = 0;  // of the reply being delivered
  QTimer loginTimeout_;
  QPointer<QProcess> ugcProcess_;
  qint64 lastSteamPokeMs_ = 0;
};
