#pragma once

// Checks run by wallpaper.apply before a scene replaces what is on screen.
// The project is untrusted: every length read from a package is bounded.

#include <QDataStream>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QString>
#include <QStringList>

namespace anispaper {

// The packages the scene engine mounts.
inline const QStringList kScenePackages{QStringLiteral("scene.pkg"),
                                        QStringLiteral("gifscene.pkg")};

// Larger scene documents are left to the engine rather than read by the daemon.
constexpr quint32 kMaxSceneBytes = 64u * 1024 * 1024;

// One entry of a PKGV package, matched without regard to case; an exact match
// wins, as in the engine. Empty when the package is unreadable or has no such entry.
inline QByteArray packageEntry(const QString &packagePath, const QString &name) {
  QFile file(packagePath);
  if (!file.open(QIODevice::ReadOnly)) return {};
  QDataStream stream(&file);
  stream.setByteOrder(QDataStream::LittleEndian);
  const auto text = [&stream]() -> QByteArray {
    quint32 size = 0;
    stream >> size;
    if (size > 4096) {
      stream.setStatus(QDataStream::ReadCorruptData);
      return {};
    }
    QByteArray value(static_cast<int>(size), Qt::Uninitialized);
    if (stream.readRawData(value.data(), value.size()) != value.size())
      stream.setStatus(QDataStream::ReadPastEnd);
    return value;
  };
  if (!text().startsWith("PKGV")) return {};
  quint32 count = 0, foundOffset = 0, foundSize = 0;
  stream >> count;
  bool found = false, exact = false;
  for (quint32 i = 0; i < count && stream.status() == QDataStream::Ok; ++i) {
    const QString entry = QString::fromUtf8(text());
    quint32 offset = 0, size = 0;
    stream >> offset >> size;
    if (!exact && (entry == name || (!found && entry.compare(name, Qt::CaseInsensitive) == 0))) {
      found = true;
      exact = entry == name;
      foundOffset = offset;
      foundSize = size;
    }
  }
  if (!found || stream.status() != QDataStream::Ok || foundSize > kMaxSceneBytes ||
      !file.seek(file.pos() + foundOffset))
    return {};
  return file.read(foundSize);
}

// The scene document with comments and trailing commas removed: Wallpaper
// Engine's editor writes them and Qt refuses the whole file over one.
inline QByteArray strictSceneJson(const QByteArray &text) {
  QByteArray out;
  out.reserve(text.size());
  bool inString = false;
  qsizetype comma = -1;  // a comma not yet followed by a value
  for (qsizetype i = 0; i < text.size(); ++i) {
    const char c = text[i];
    if (inString) {
      out += c;
      if (c == '\\' && i + 1 < text.size()) out += text[++i];
      else if (c == '"') inString = false;
      continue;
    }
    if (c == '/' && i + 1 < text.size() && (text[i + 1] == '/' || text[i + 1] == '*')) {
      const qsizetype end = text[i + 1] == '/' ? text.indexOf('\n', i) : text.indexOf("*/", i + 2);
      i = end < 0 ? text.size() : (text[i + 1] == '/' ? end - 1 : end + 1);
      continue;
    }
    if ((c == '}' || c == ']') && comma >= 0) out[comma] = ' ';
    if (c == ',') comma = out.size();
    else if (!QChar::isSpace(uchar(c))) comma = -1;
    inString = c == '"';
    out += c;
  }
  return out;
}

// Why this scene project cannot be rendered, or empty when the engine may try.
inline QString sceneProjectProblem(const QString &projectDir, const QString &sceneFile) {
  if (projectDir.isEmpty() || !QFileInfo(projectDir).isDir())
    return QStringLiteral("scene project directory does not exist: %1").arg(projectDir);

  const QFileInfo loose(sceneFile);
  bool usable = loose.isFile() && loose.size() > 0;
  QByteArray scene;
  if (QFile file(sceneFile);
      usable && loose.size() <= kMaxSceneBytes && file.open(QIODevice::ReadOnly))
    scene = file.readAll();
  for (const QString &package : kScenePackages) {
    const QFileInfo info(projectDir + QLatin1Char('/') + package);
    if (!info.isFile() || info.size() == 0) continue;
    usable = true;
    if (scene.isEmpty()) scene = packageEntry(info.filePath(), loose.fileName());
  }
  if (!usable)
    return QStringLiteral("scene project has neither a usable loose scene file nor scene.pkg: %1")
        .arg(projectDir);

  // A document Qt cannot parse is left to the engine, which is more lenient.
  const QJsonValue general =
      QJsonDocument::fromJson(strictSceneJson(scene)).object().value(QStringLiteral("general"));
  if (general.isObject() &&
      !general.toObject().value(QStringLiteral("orthogonalprojection")).isObject())
    return QStringLiteral("This wallpaper is a 3D scene, which is not supported yet");
  return {};
}

}  // namespace anispaper
