// A stand-in for steamcommunity.com, shared by the UI tests.  Include after
// REQUIRE is defined.
#pragma once
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkProxy>
#include <QProcess>
#include <QSslCertificate>
#include <QSslConfiguration>
#include <QSslKey>
#include <QSslSocket>
#include <QTcpServer>
#include <functional>
#include <memory>

static QByteArray steamFile(const QString &path) {
  QFile file(path);
  REQUIRE(file.open(QIODevice::ReadOnly));
  return file.readAll();
}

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
  const auto certs = QSslCertificate::fromData(steamFile(dir + "/fake.crt"));
  REQUIRE(certs.size() == 1);
  steam.tls = QSslConfiguration::defaultConfiguration();
  steam.tls.setLocalCertificate(certs.first());
  steam.tls.setPrivateKey(QSslKey(steamFile(dir + "/fake.key"), QSsl::Rsa));
  auto trusted = QSslConfiguration::defaultConfiguration();
  trusted.addCaCertificates(certs);
  QSslConfiguration::setDefaultConfiguration(trusted);
  REQUIRE(steam.listen(QHostAddress::LocalHost));
  QNetworkProxy::setApplicationProxy({QNetworkProxy::HttpProxy, "127.0.0.1", steam.serverPort()});
}
