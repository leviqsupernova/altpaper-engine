#pragma once

#include <QDir>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonValue>
#include <QString>
#include <QStringList>
#include <QUrl>
#include <QtGlobal>

#include <cmath>

// Wallpaper Engine project.json `general.properties` helpers.  The schema is
// an object of named entries, each typically `{type, text, value, ...}`.
namespace WallpaperProperties {

inline QString encodeValue(const QJsonValue &value) {
  if (value.isBool()) {
    return value.toBool() ? QStringLiteral("1") : QStringLiteral("0");
  }
  if (value.isDouble()) {
    const double number = value.toDouble();
    if (!std::isfinite(number)) return {};
    if (number == std::floor(number) && number >= -1e15 && number <= 1e15) {
      return QString::number(static_cast<qint64>(number));
    }
    return QString::number(number, 'g', 15);
  }
  if (value.isString()) return value.toString();
  return {};
}

// Set by the daemon on a file-like property whose value it vouches for: a file
// shipped by a preset, or a path the user picked.  The web child lets the page
// read exactly these outside the wallpaper folder.  Authors cannot set it: the
// catalog removes it from manifests.
inline const QString kGrantKey = QStringLiteral("anispaperGrant");

// The form of an override that setProperties or a preset checked as a path.
// Only this form is granted: a wallpaper update can turn a property that took
// any string into a file one.
// Marks a property the daemon added (speed): the renderer applies it itself, so
// it is not handed to the wallpaper's own page or scene.
inline const QString kBuiltinKey = QStringLiteral("builtin");

inline QJsonObject pickedPath(const QString &path) { return {{kGrantKey, path}}; }

inline bool isFileProperty(const QJsonObject &property) {
  const QString type = property.value(QStringLiteral("type")).toString();
  return type == QStringLiteral("file") || type == QStringLiteral("scenetexture") ||
         type == QStringLiteral("directory");
}

inline QStringList grantedPaths(const QJsonObject &schema) {
  QStringList paths;
  for (auto it = schema.begin(); it != schema.end(); ++it) {
    const QJsonObject property = it.value().toObject();
    if (!property.value(kGrantKey).toBool() || !isFileProperty(property)) continue;
    const QString path = QFileInfo(property.value(QStringLiteral("value")).toString())
                             .canonicalFilePath();
    if (!path.isEmpty()) paths << path;
  }
  return paths;
}

inline bool isUserFacing(const QJsonObject &property) {
  if (property.value(QStringLiteral("hidden")).toBool()) return false;
  const QString type = property.value(QStringLiteral("type")).toString();
  return type == QStringLiteral("bool") || type == QStringLiteral("slider") ||
         type == QStringLiteral("color") || type == QStringLiteral("combo") ||
         type == QStringLiteral("textinput") || type == QStringLiteral("file") ||
         type == QStringLiteral("directory");
}

inline QJsonObject mergeOverrides(const QJsonObject &schema,
                                  const QJsonObject &overrides) {
  if (overrides.isEmpty()) return schema;
  QJsonObject merged = schema;
  for (auto it = overrides.begin(); it != overrides.end(); ++it) {
    const QJsonValue current = merged.value(it.key());
    if (!current.isObject() || it.value().isNull()) continue;
    QJsonObject property = current.toObject();
    const bool picked = it.value().isObject();
    const QJsonValue value = picked ? it.value().toObject().value(kGrantKey) : it.value();
    property.insert(QStringLiteral("value"), value);
    if (picked && isFileProperty(property) && QDir::isAbsolutePath(value.toString())) {
      property.insert(kGrantKey, true);
    } else {
      property.remove(kGrantKey);
    }
    merged.insert(it.key(), property);
  }
  return merged;
}

// Pages build URLs as 'file:///' + value, so a '#' or '?' in a name must be
// escaped.
inline QString encodePath(const QString &path) {
  return QString::fromLatin1(QUrl::toPercentEncoding(path, "/:"));
}

// The files of each picked folder, which Wallpaper Engine hands to the page.
inline QJsonObject directoryFiles(const QJsonObject &schema) {
  QJsonObject result;
  for (auto it = schema.begin(); it != schema.end(); ++it) {
    const QJsonObject property = it.value().toObject();
    if (!property.value(kGrantKey).toBool() ||
        property.value(QStringLiteral("type")).toString() != QStringLiteral("directory")) {
      continue;
    }
    const bool video =
        property.value(QStringLiteral("fileType")).toString() == QStringLiteral("video");
    const QStringList filters =
        video ? QStringList{"*.mp4", "*.webm", "*.ogv"}
              : QStringList{"*.jpg", "*.jpeg", "*.png", "*.gif", "*.bmp", "*.webp", "*.svg"};
    const QDir dir(property.value(QStringLiteral("value")).toString());
    QJsonArray files;
    for (const QFileInfo &file : dir.entryInfoList(
             filters, QDir::Files | QDir::Readable | QDir::NoSymLinks, QDir::Name)) {
      files.append(encodePath(file.absoluteFilePath()));
      if (files.size() >= 1000) break;
    }
    result.insert(it.key(), files);
  }
  return result;
}

inline QJsonObject applyUserPropertiesPayload(const QJsonObject &schema) {
  QJsonObject payload;
  for (auto it = schema.begin(); it != schema.end(); ++it) {
    if (!it.value().isObject()) continue;
    QJsonObject property = it.value().toObject();
    if (property.value(kBuiltinKey).toBool() ||
        (!isUserFacing(property) && !property.contains(QStringLiteral("value")))) {
      continue;
    }
    if (property.value(kGrantKey).toBool()) {
      property.insert(QStringLiteral("value"),
                      encodePath(property.value(QStringLiteral("value")).toString()));
    }
    payload.insert(it.key(), property);
  }
  return payload;
}

inline QString applyUserPropertiesScript(const QJsonObject &schema) {
  const QJsonObject payload = applyUserPropertiesPayload(schema);
  if (payload.isEmpty()) return {};
  const QByteArray json =
      QJsonDocument(payload).toJson(QJsonDocument::Compact);
  const QByteArray dirs =
      QJsonDocument(directoryFiles(schema)).toJson(QJsonDocument::Compact);
  // Both values go into one arg() call: encoded paths contain '%' sequences.
  return QStringLiteral(
             "(function(){"
             "const props=%1;"
             "window.__anispaperUserProperties=props;"
             "const dirs=%2;"
             // Pages wait for the callback, so it also fires with no file.
             "window.wallpaperRequestRandomFileForProperty=function(n,cb){"
             "const f=dirs[n]||[];"
             "if(typeof cb==='function'){"
             "setTimeout(function(){cb(n,f[Math.floor(Math.random()*f.length)]||'');},0);"
             "}};"
             "function deliver(){"
             "try{"
             "const l=window.wallpaperPropertyListener;"
             "if(l&&typeof l.applyUserProperties==='function'){"
             "l.applyUserProperties(props);"
             "}"
             "}catch(e){}"
             "try{"
             "const l=window.wallpaperPropertyListener;"
             "if(l&&typeof l.userDirectoryFilesAddedOrChanged==='function'"
             "&&!window.__anispaperDirsSent){"
             "window.__anispaperDirsSent=true;"
             "for(const n in dirs){"
             "if(dirs[n].length)l.userDirectoryFilesAddedOrChanged(n,dirs[n]);"
             "}}"
             "}catch(e){}"
             "}"
             "if(document.readyState==='loading'){"
             "document.addEventListener('DOMContentLoaded',deliver);"
             "}else{deliver();}"
             "setTimeout(deliver,0);"
             "setTimeout(deliver,250);"
             "setTimeout(deliver,1000);"
             "})();")
      .arg(QString::fromUtf8(json), QString::fromUtf8(dirs));
}

inline QStringList setPropertyAssignments(const QJsonObject &schema) {
  QStringList assignments;
  for (auto it = schema.begin(); it != schema.end(); ++it) {
    if (!it.value().isObject()) continue;
    const QJsonObject property = it.value().toObject();
    if (property.value(kBuiltinKey).toBool() || !isUserFacing(property) ||
        !property.contains(QStringLiteral("value"))) {
      continue;
    }
    const QJsonValue value = property.value(QStringLiteral("value"));
    if (value.isNull() || value.isUndefined() || value.isArray() ||
        value.isObject()) {
      continue;
    }
    const QString encoded = encodeValue(value);
    if (encoded.contains(QLatin1Char('\n')) ||
        encoded.contains(QLatin1Char('\r'))) {
      continue;
    }
    assignments << (it.key() + QLatin1Char('=') + encoded);
    if (assignments.size() >= 512) break;
  }
  return assignments;
}

// The declared combo option a client's value names, in the author's own type (a
// number and its text name the same one); undefined if it names none.
inline QJsonValue comboOption(const QJsonArray &options, const QJsonValue &value) {
  QJsonValue spelled(QJsonValue::Undefined);
  for (const QJsonValue &entry : options) {
    const QJsonValue option =
        entry.isObject() ? entry.toObject().value(QStringLiteral("value")) : entry;
    if (option == value) return option;
    if (spelled.isUndefined() && !value.isBool() && (option.isDouble() || option.isString()) &&
        encodeValue(option) == encodeValue(value)) {
      spelled = option;
    }
  }
  return spelled;
}

inline bool validOverrideValue(const QJsonValue &value) {
  if (value.isBool() || value.isString()) return true;
  if (!value.isDouble()) return false;
  return std::isfinite(value.toDouble());
}

}  // namespace WallpaperProperties
