#pragma once

// Layout mode and placement: what the user chose, the screens it applies to,
// and the file that tells the Plasma views about both.

#include "../common/layout.h"

#include <QDir>
#include <QHash>
#include <QJsonDocument>
#include <QRect>
#include <QSaveFile>
#include <QStringList>

namespace anispaper {

struct LayoutState {
  QString mode = QStringLiteral("separate");
  QHash<QString, Placement> placement;  // by output name, "clone" or "span"
  QString defaultFit = QStringLiteral("fill");

  bool shared() const { return mode != QLatin1String("separate"); }

  QString key(const QString &output) const { return shared() ? mode : output; }

  Placement placementFor(const QString &output) const {
    return placement.value(key(output), Placement{defaultFit, 0.0, 0.0});
  }

  // wallpapers.json, version 3.
  void load(const QJsonObject &root) {
    const QString stored = root.value("mode").toString();
    if (validLayoutMode(stored)) mode = stored;
    const QJsonObject entries = root.value("placement").toObject();
    for (auto it = entries.begin(); it != entries.end() && placement.size() < 64; ++it) {
      if (it.key().isEmpty() || it.key().size() > 256 || !it.value().isObject()) continue;
      placement.insert(it.key(), Placement::fromJson(it.value().toObject(), {defaultFit, 0, 0}));
    }
  }

  QJsonObject placementJson() const {
    QJsonObject result;
    for (auto it = placement.cbegin(); it != placement.cend(); ++it)
      result.insert(it.key(), it.value().toJson());
    return result;
  }

  // Applies a layout.set request; all or nothing.
  bool patch(const QJsonObject &params, QString *error) {
    LayoutState next = *this;
    for (auto it = params.begin(); it != params.end(); ++it) {
      if (it.key() == QLatin1String("mode")) {
        if (!validLayoutMode(it.value().toString())) {
          *error = QStringLiteral("mode must be separate, clone or span");
          return false;
        }
        next.mode = it.value().toString();
      } else if (it.key() != QLatin1String("placement") || !it.value().isObject()) {
        *error = QStringLiteral("only mode and placement can be set");
        return false;
      }
    }
    const QJsonObject entries = params.value("placement").toObject();
    for (auto it = entries.begin(); it != entries.end(); ++it) {
      const QJsonObject change = it.value().toObject();
      bool valid = it.value().isObject() && !it.key().isEmpty() && it.key().size() <= 256;
      for (auto field = change.begin(); valid && field != change.end(); ++field) {
        if (field.key() == QLatin1String("fit")) {
          valid = validFit(field.value().toString());
        } else {
          valid = (field.key() == QLatin1String("ox") || field.key() == QLatin1String("oy")) &&
                  field.value().isDouble() && field.value().toDouble() >= -1.0 &&
                  field.value().toDouble() <= 1.0;
        }
      }
      if (!valid) {
        *error = QStringLiteral("placement needs fit (fill, fit, stretch, centre) and ox, oy in -1..1");
        return false;
      }
      next.placement.insert(
          it.key(), Placement::fromJson(change, next.placement.value(
                                                    it.key(), {next.defaultFit, 0, 0})));
      if (next.placement.size() > 64) {
        *error = QStringLiteral("too many placement keys");
        return false;
      }
    }
    *this = next;
    return true;
  }

  static QRect geometry(const QJsonObject &output) {
    const QJsonObject g = output.value("geometry").toObject();
    return {g.value("x").toInt(), g.value("y").toInt(), g.value("width").toInt(),
            g.value("height").toInt()};
  }

  // Screen positions are the compositor's logical ones, sizes physical.  Each
  // x/y is converted with that screen's integer scale, which is all wl_output
  // reports.
  // shortcut: fractional scaling next to a second screen can leave span off by
  // the scale ratio; use xdg-output logical sizes when that setup exists.
  static QRect physicalRect(const QJsonObject &output) {
    const QRect g = geometry(output);
    const int scale = qMax(1, output.value("bufferScale").toInt(1));
    return {g.x() * scale, g.y() * scale, g.width(), g.height()};
  }

  QHash<QString, ScreenView> views(const QJsonArray &outputs) const {
    QRect all;
    for (const QJsonValue &value : outputs) all |= physicalRect(value.toObject());
    QHash<QString, ScreenView> result;
    for (const QJsonValue &value : outputs) {
      const QJsonObject output = value.toObject();
      const QString name = output.value("name").toString();
      const QRect rect = physicalRect(output);
      if (name.isEmpty() || rect.isEmpty()) continue;
      const QRectF frame = mode == QLatin1String("span")
                               ? QRectF(all.translated(-rect.topLeft()))
                               : QRectF(QPointF(0, 0), QSizeF(rect.size()));
      result.insert(name, {shared() ? kSharedOutput : name, rect.size(), frame,
                           placementFor(name)});
    }
    return result;
  }

  // The reply of layout.get and layout.set.
  QJsonObject toJson(const QJsonArray &outputs) const {
    QJsonArray list;
    QJsonObject effective;
    for (const QJsonValue &value : outputs) {
      const QJsonObject output = value.toObject();
      const QString name = output.value("name").toString();
      const QRect rect = physicalRect(output);
      list.append(QJsonObject{{"name", name}, {"x", rect.x()}, {"y", rect.y()},
                              {"width", rect.width()}, {"height", rect.height()},
                              {"scale", output.value("bufferScale").toInt(1)}});
      effective.insert(key(name), placementFor(name).toJson());
    }
    for (auto it = placement.cbegin(); it != placement.cend(); ++it)
      effective.insert(it.key(), it.value().toJson());
    return {{"mode", mode}, {"outputs", list}, {"placement", effective}};
  }

  // Atomic, so a view never reads half a file.
  bool publish(const QString &runtimeDir, const QJsonArray &outputs) const {
    if (runtimeDir.isEmpty()) return false;
    QJsonObject screens;
    const auto current = views(outputs);
    for (auto it = current.cbegin(); it != current.cend(); ++it)
      screens.insert(it.key(), it.value().toJson());
    QSaveFile file(QDir(runtimeDir).filePath(kLayoutFileName));
    if (!file.open(QIODevice::WriteOnly)) return false;
    file.write(QJsonDocument(QJsonObject{{"outputs", screens}}).toJson(QJsonDocument::Compact));
    return file.commit();
  }
};

}  // namespace anispaper
