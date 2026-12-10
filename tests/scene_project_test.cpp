#include "../src/common/scene_project.h"

#include <QTemporaryDir>

#include <cassert>

namespace {
void write(const QString &path, const QByteArray &data) {
  QFile file(path);
  const bool written = file.open(QIODevice::WriteOnly) && file.write(data) == data.size();
  assert(written);
}

QByteArray package(const QList<QPair<QByteArray, QByteArray>> &files) {
  QByteArray out, blob;
  QDataStream stream(&out, QIODevice::WriteOnly);
  stream.setByteOrder(QDataStream::LittleEndian);
  stream.writeBytes("PKGV0019", 8);
  stream << quint32(files.size());
  for (const auto &[name, data] : files) {
    stream.writeBytes(name.constData(), name.size());
    stream << quint32(blob.size()) << quint32(data.size());
    blob += data;
  }
  return out + blob;
}

QByteArray package(const QByteArray &name, const QByteArray &data) { return package({{name, data}}); }

const QByteArray kFlat = R"({"general":{"orthogonalprojection":{"auto":true}}})";
const QByteArray kPerspective = R"({"general":{"orthogonalprojection":null}})";
}  // namespace

int main() {
  QTemporaryDir dir;
  const QString root = dir.path();
  const auto problem = [&root](const QString &scene) {
    return anispaper::sceneProjectProblem(root, root + QLatin1Char('/') + scene);
  };

  assert(problem("scene.json").contains("neither"));

  // A template (GIF) project ships gifscene.pkg only.
  write(root + "/gifscene.pkg", package("gifscene.json", kFlat));
  assert(problem("gifscene.json").isEmpty());

  write(root + "/scene.pkg", package("Scene.json", kPerspective));
  assert(problem("scene.json").contains("3D scene"));

  // Names that differ only in case: the exact one is what the engine loads.
  write(root + "/scene.pkg", package({{"Scene.json", kPerspective}, {"scene.json", kFlat}}));
  assert(problem("scene.json").isEmpty());
  write(root + "/scene.pkg", package({{"SCENE.JSON", kFlat}, {"scene.json", kPerspective}}));
  assert(problem("scene.json").contains("3D scene"));
  write(root + "/scene.pkg", package("Scene.json", kPerspective));

  // A loose file wins over the package; unparsable ones are the engine's call.
  write(root + "/scene.json", kFlat);
  assert(problem("scene.json").isEmpty());
  write(root + "/scene.json", "{\"a\":[1,],}");
  assert(problem("scene.json").isEmpty());

  // What the editor writes, and Qt alone refuses: still told apart.
  write(root + "/scene.json",
        "\xef\xbb\xbf// made up\n{\"general\": {\"orthogonalprojection\": null, /* 3D */},\n}");
  assert(problem("scene.json").contains("3D scene"));
  write(root + "/scene.json",
        "{\"url\": \"http://a/*b\", \"general\": {\"orthogonalprojection\": {\"auto\": true,},},}");
  assert(problem("scene.json").isEmpty());

  // A truncated or hostile package is not read past its end.
  assert(QFile::remove(root + "/scene.json"));
  write(root + "/scene.pkg", package("scene.json", kPerspective).left(20));
  assert(problem("scene.json").isEmpty());
  write(root + "/scene.pkg", QByteArray("\xff\xff\xff\x7f", 4));
  assert(problem("scene.json").isEmpty());
  return 0;
}
