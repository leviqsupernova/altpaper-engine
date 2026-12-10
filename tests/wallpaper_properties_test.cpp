#include "../src/renderers/wallpaper_properties.h"

#include <QDir>
#include <QJsonArray>
#include <QJsonObject>
#include <QTemporaryDir>
#include <cstdio>

int main() {
  QJsonObject schema{
      {QStringLiteral("bloom"),
       QJsonObject{{QStringLiteral("type"), QStringLiteral("bool")},
                   {QStringLiteral("value"), false}}},
      {QStringLiteral("tint"),
       QJsonObject{{QStringLiteral("type"), QStringLiteral("color")},
                   {QStringLiteral("value"), QStringLiteral("1 0 0")}}},
      {QStringLiteral("label"),
       QJsonObject{{QStringLiteral("type"), QStringLiteral("text")},
                   {QStringLiteral("value"), QStringLiteral("skip")}}},
  };
  const QJsonObject merged = WallpaperProperties::mergeOverrides(
      schema, QJsonObject{{QStringLiteral("bloom"), true}});
  if (merged.value(QStringLiteral("bloom")).toObject().value(QStringLiteral("value")).toBool() !=
      true) {
    std::fprintf(stderr, "wallpaper_properties_test: bloom override missing\\n");
    return 1;
  }
  const QStringList assignments = WallpaperProperties::setPropertyAssignments(merged);
  if (!assignments.contains(QStringLiteral("bloom=1")) ||
      !assignments.contains(QStringLiteral("tint=1 0 0")) ||
      assignments.contains(QStringLiteral("label=skip"))) {
    std::fprintf(stderr, "wallpaper_properties_test: assignment list is wrong\\n");
    return 1;
  }
  const QString script = WallpaperProperties::applyUserPropertiesScript(merged);
  if (!script.contains(QStringLiteral("applyUserProperties")) ||
      !script.contains(QStringLiteral("\"bloom\""))) {
    std::fprintf(stderr, "wallpaper_properties_test: inject script missing payload\\n");
    return 1;
  }

  // A combo takes a declared option, in the author's type.
  const QJsonArray options{QJsonObject{{QStringLiteral("value"), true}},
                           QJsonObject{{QStringLiteral("value"), 2}},
                           QStringLiteral("1")};
  const auto option = [&options](const QJsonValue &value) {
    return WallpaperProperties::comboOption(options, value);
  };
  if (option(true) != QJsonValue(true) || option(2) != QJsonValue(2) ||
      option(QStringLiteral("2")) != QJsonValue(2) || option(1) != QJsonValue(QStringLiteral("1")) ||
      !option(false).isUndefined() || !option(3).isUndefined() ||
      !option(QStringLiteral("true")).isUndefined()) {
    std::fprintf(stderr, "wallpaper_properties_test: combo options are matched wrongly\n");
    return 1;
  }

  // User-picked paths: granted, URL-encoded for the page, raw for scenes.
  QTemporaryDir dir;
  const QString picture = dir.filePath(QStringLiteral("my #1.png"));
  QFile(picture).open(QIODevice::WriteOnly);
  QFile(dir.filePath(QStringLiteral("notes.txt"))).open(QIODevice::WriteOnly);
  const QJsonObject files{
      {QStringLiteral("image"), QJsonObject{{QStringLiteral("type"), QStringLiteral("file")},
                                            {QStringLiteral("value"), QStringLiteral("a.png")}}},
      {QStringLiteral("folder"),
       QJsonObject{{QStringLiteral("type"), QStringLiteral("directory")}}},
  };
  // A string stored while the property had another type was never checked.
  if (!WallpaperProperties::grantedPaths(WallpaperProperties::mergeOverrides(
          files, QJsonObject{{QStringLiteral("folder"), dir.path()}}))
           .isEmpty()) {
    std::fprintf(stderr, "wallpaper_properties_test: an unchecked string is granted\n");
    return 1;
  }
  const QJsonObject picked = WallpaperProperties::mergeOverrides(
      files, QJsonObject{{QStringLiteral("image"), WallpaperProperties::pickedPath(picture)},
                         {QStringLiteral("folder"), WallpaperProperties::pickedPath(dir.path())}});
  if (!picked.value(QStringLiteral("image")).toObject().value(WallpaperProperties::kGrantKey).toBool() ||
      WallpaperProperties::grantedPaths(picked).size() != 2 ||
      !WallpaperProperties::setPropertyAssignments(picked).contains(
          QStringLiteral("image=") + picture)) {
    std::fprintf(stderr, "wallpaper_properties_test: picked paths are not granted\n");
    return 1;
  }
  const QString sent = WallpaperProperties::applyUserPropertiesPayload(picked)
                           .value(QStringLiteral("image")).toObject()
                           .value(QStringLiteral("value")).toString();
  if (!sent.endsWith(QStringLiteral("/my%20%231.png"))) {
    std::fprintf(stderr, "wallpaper_properties_test: path is not URL-encoded\n");
    return 1;
  }
  const QJsonArray listed = WallpaperProperties::directoryFiles(picked)
                                .value(QStringLiteral("folder")).toArray();
  if (listed.size() != 1 || listed.first().toString() != sent) {
    std::fprintf(stderr, "wallpaper_properties_test: directory listing is wrong\n");
    return 1;
  }
  const QJsonObject cleared = WallpaperProperties::mergeOverrides(
      picked, QJsonObject{{QStringLiteral("image"), QString()},
                          {QStringLiteral("folder"), QJsonValue::Null}});
  if (cleared.value(QStringLiteral("image")).toObject().contains(WallpaperProperties::kGrantKey) ||
      cleared.value(QStringLiteral("folder")).toObject().value(QStringLiteral("value")).toString() !=
          dir.path()) {
    std::fprintf(stderr, "wallpaper_properties_test: clearing or null override is wrong\n");
    return 1;
  }
  // The daemon's own speed control is the renderer's business, not the wallpaper's.
  const QJsonObject builtin{
      {QStringLiteral("speed"), QJsonObject{{QStringLiteral("type"), QStringLiteral("slider")},
                                            {QStringLiteral("value"), 2},
                                            {WallpaperProperties::kBuiltinKey, true}}}};
  if (!WallpaperProperties::applyUserPropertiesPayload(builtin).isEmpty() ||
      !WallpaperProperties::setPropertyAssignments(builtin).isEmpty()) {
    std::fprintf(stderr, "wallpaper_properties_test: a built-in property reached the wallpaper\n");
    return 1;
  }
  return 0;
}
