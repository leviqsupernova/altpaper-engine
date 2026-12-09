// Isolated QQuickView around the real plugin item.
// Usage: viewer <name> [seconds] [screenshot.png]
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QGuiApplication>
#include <QQmlEngine>
#include <QQuickItem>
#include <QQuickView>
#include <QTemporaryDir>
#include <QTimer>
#include <QUrl>

#include <cstdio>

int main(int argc, char **argv) {
  QGuiApplication app(argc, argv);
  const QString name = argc > 1 ? QString::fromLocal8Bit(argv[1]) : QStringLiteral("PROOF-1");
  const int seconds = argc > 2 ? QString::fromLocal8Bit(argv[2]).toInt() : 40;
  const QString shot = argc > 3 ? QString::fromLocal8Bit(argv[3]) : QString();

  QTemporaryDir directory;
  QFile qml(directory.filePath(QStringLiteral("view.qml")));
  if (!qml.open(QIODevice::WriteOnly)) return 1;
  // Same stack as the wallpaper's main.qml: zero-copy item over the SHM image.
  qml.write(
      "import QtQuick\nimport org.anispaper.frame 1.0\n"
      "Rectangle { id: root; color: '#0A0D14'; property string output\n"
      "  DmabufFrame { id: zeroCopy; objectName: 'frame'; anchors.fill: parent; z: 1; output: root.output }\n"
      "  Image { anchors.fill: parent; visible: !zeroCopy.active; cache: false; retainWhileLoading: true\n"
      "    source: 'image://anispaper/' + (root.output || 'unknown') + '?f=' + watcher.frameNo }\n"
      "  FrameWatcher { id: watcher; output: root.output } }\n");
  qml.close();

  QQuickView view;
  view.engine()->addImportPath(QStringLiteral(ANISPAPER_FRAME_QML_IMPORT_PATH));
  view.setTitle(QStringLiteral("anispaper dmabuf proof"));
  view.setResizeMode(QQuickView::SizeRootObjectToView);
  view.resize(1280, 720);
  view.setSource(QUrl::fromLocalFile(qml.fileName()));
  if (view.status() != QQuickView::Ready) return 1;
  QQuickItem *frame = view.rootObject()->findChild<QQuickItem *>(QStringLiteral("frame"));
  if (!frame) return 1;
  view.rootObject()->setProperty("output", name);

  qulonglong swapped = 0;
  QElapsedTimer clock;
  clock.start();
  QObject::connect(&view, &QQuickWindow::frameSwapped, &app, [&] { ++swapped; },
                   Qt::QueuedConnection);
  if (qEnvironmentVariableIsSet("ANISPAPER_VIEWER_FULLSCREEN")) view.showFullScreen();
  else view.show();

  // ANISPAPER_VIEWER_WATCH=1: report blank pictures (flashes) and path changes.
  QTimer watch;
  int blank = 0, grabs = 0;
  bool wasActive = false;
  QObject::connect(&watch, &QTimer::timeout, &app, [&] {
    const bool active = frame->property("active").toBool();
    if (active != wasActive) {
      std::printf("watch: t=%.1f zeroCopy=%d\n", clock.elapsed() / 1000.0, active);
      wasActive = active;
    }
    const QImage image = view.grabWindow().scaled(64, 36);
    if (image.isNull() || clock.elapsed() < 5000) return;
    int dark = 0;
    for (int y = 0; y < image.height(); ++y)
      for (int x = 0; x < image.width(); ++x)
        if (qGray(image.pixel(x, y)) < 16) ++dark;
    ++grabs;
    if (dark > image.width() * image.height() * 9 / 10) {
      ++blank;
      std::printf("watch: t=%.1f BLANK\n", clock.elapsed() / 1000.0);
    }
    std::fflush(stdout);
  });
  if (qEnvironmentVariableIsSet("ANISPAPER_VIEWER_WATCH")) watch.start(30);

  QTimer::singleShot(seconds * 1000, &app, [&] {
    const bool active = frame->property("active").toBool();
    std::printf("viewer: api=%d active=%d frame=%dx%d swapped=%llu fps=%.1f\n",
                static_cast<int>(view.rendererInterface()->graphicsApi()), active,
                frame->property("frameWidth").toInt(), frame->property("frameHeight").toInt(),
                swapped, swapped * 1000.0 / clock.elapsed());
    if (watch.isActive()) std::printf("watch: grabs=%d blank=%d\n", grabs, blank);
    if (!shot.isEmpty()) view.grabWindow().save(shot);
    app.exit(active || qEnvironmentVariableIsSet("ANISPAPER_VIEWER_ALLOW_SHM") ? 0 : 2);
  });
  return app.exec();
}
