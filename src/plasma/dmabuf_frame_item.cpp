#include "dmabuf_frame_item.h"

#include "../bridge/frame_bridge.h"
#include "frame_geometry.h"

#include <QDebug>
#include <QOpenGLContext>
#include <QOpenGLExtraFunctions>
#include <QOpenGLFunctions>
#include <QQuickWindow>
#include <QSGSimpleTextureNode>
#include <qsgtexture_platform.h>

#include <EGL/egl.h>
#include <EGL/eglext.h>

namespace dmabuf = anispaper::dmabuf;

namespace {

// Owns the imported textures.  Created and destroyed on the render thread with
// the scene graph's context current.
class RingNode final : public QSGSimpleTextureNode {
 public:
  ~RingNode() override { clear(); }

  void clear() {
    release(textures_, ids_);
    textures_.clear();
    ids_.clear();
  }

  static void release(const QList<QSGTexture *> &textures, const std::vector<GLuint> &ids) {
    qDeleteAll(textures);
    if (!ids.empty() && QOpenGLContext::currentContext()) {
      QOpenGLContext::currentContext()->functions()->glDeleteTextures(
          static_cast<GLsizei>(ids.size()), ids.data());
    }
  }

  bool import(const std::vector<dmabuf::Buffer> &ring, QQuickWindow *window) {
    QOpenGLContext *context = QOpenGLContext::currentContext();
    const EGLDisplay display = eglGetCurrentDisplay();
    if (!context || display == EGL_NO_DISPLAY) return false;
    const auto createImage = reinterpret_cast<PFNEGLCREATEIMAGEKHRPROC>(
        eglGetProcAddress("eglCreateImageKHR"));
    const auto destroyImage = reinterpret_cast<PFNEGLDESTROYIMAGEKHRPROC>(
        eglGetProcAddress("eglDestroyImageKHR"));
    using ImageTarget = void (*)(GLenum, void *);
    const auto imageTarget = reinterpret_cast<ImageTarget>(
        eglGetProcAddress("glEGLImageTargetTexture2DOES"));
    if (!createImage || !destroyImage || !imageTarget) return false;

    QOpenGLFunctions *gl = context->functions();
    std::vector<GLuint> ids;
    QList<QSGTexture *> textures;
    bool ok = true;
    for (const dmabuf::Buffer &buffer : ring) {
      static constexpr EGLint kPlane[dmabuf::kMaxPlanes][5] = {
          {EGL_DMA_BUF_PLANE0_FD_EXT, EGL_DMA_BUF_PLANE0_OFFSET_EXT,
           EGL_DMA_BUF_PLANE0_PITCH_EXT, EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT,
           EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT},
          {EGL_DMA_BUF_PLANE1_FD_EXT, EGL_DMA_BUF_PLANE1_OFFSET_EXT,
           EGL_DMA_BUF_PLANE1_PITCH_EXT, EGL_DMA_BUF_PLANE1_MODIFIER_LO_EXT,
           EGL_DMA_BUF_PLANE1_MODIFIER_HI_EXT},
          {EGL_DMA_BUF_PLANE2_FD_EXT, EGL_DMA_BUF_PLANE2_OFFSET_EXT,
           EGL_DMA_BUF_PLANE2_PITCH_EXT, EGL_DMA_BUF_PLANE2_MODIFIER_LO_EXT,
           EGL_DMA_BUF_PLANE2_MODIFIER_HI_EXT},
          {EGL_DMA_BUF_PLANE3_FD_EXT, EGL_DMA_BUF_PLANE3_OFFSET_EXT,
           EGL_DMA_BUF_PLANE3_PITCH_EXT, EGL_DMA_BUF_PLANE3_MODIFIER_LO_EXT,
           EGL_DMA_BUF_PLANE3_MODIFIER_HI_EXT}};
      const dmabuf::Message &info = buffer.info;
      std::vector<EGLint> attributes{
          EGL_WIDTH, static_cast<EGLint>(info.width),
          EGL_HEIGHT, static_cast<EGLint>(info.height),
          EGL_LINUX_DRM_FOURCC_EXT, static_cast<EGLint>(info.fourcc)};
      for (uint32_t p = 0; p < info.planes; ++p) {
        attributes.insert(attributes.end(),
                          {kPlane[p][0], buffer.fd[p], kPlane[p][1],
                           static_cast<EGLint>(info.offset[p]), kPlane[p][2],
                           static_cast<EGLint>(info.stride[p])});
        if (info.modifier != dmabuf::kModifierInvalid) {
          attributes.insert(
              attributes.end(),
              {kPlane[p][3], static_cast<EGLint>(info.modifier & 0xffffffffULL),
               kPlane[p][4], static_cast<EGLint>(info.modifier >> 32)});
        }
      }
      attributes.push_back(EGL_NONE);
      const EGLImageKHR image = createImage(display, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT,
                                            nullptr, attributes.data());
      if (image == EGL_NO_IMAGE_KHR) {
        qWarning("anispaper: dmabuf import failed (EGL 0x%x)", eglGetError());
        ok = false;
        break;
      }
      GLuint id = 0;
      GLint previous = 0;
      gl->glGetIntegerv(GL_TEXTURE_BINDING_2D, &previous);
      gl->glGenTextures(1, &id);
      gl->glBindTexture(GL_TEXTURE_2D, id);
      gl->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
      gl->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
      gl->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
      gl->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
      while (gl->glGetError() != GL_NO_ERROR) {
      }
      imageTarget(GL_TEXTURE_2D, image);
      ok = gl->glGetError() == GL_NO_ERROR;
      gl->glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(previous));
      destroyImage(display, image);
      ids.push_back(id);
      if (!ok) break;
      // No alpha flag: wallpaper frames are opaque, so no blending.
      textures.push_back(QNativeInterface::QSGOpenGLTexture::fromNative(
          id, window, QSize(static_cast<int>(info.width), static_cast<int>(info.height))));
    }
    if (!ok) {
      release(textures, ids);
      return false;
    }
    // The old set goes only after the node points at a new texture.
    const QList<QSGTexture *> oldTextures = textures_;
    const std::vector<GLuint> oldIds = ids_;
    textures_ = textures;
    ids_ = ids;
    setTexture(textures_.front());
    release(oldTextures, oldIds);
    return true;
  }

  // The imported set, to notice that the item has moved on to another one.
  std::shared_ptr<std::vector<dmabuf::Buffer>> source;

  void show(uint32_t index) {
    if (index >= static_cast<uint32_t>(textures_.size())) return;
    setTexture(textures_.at(static_cast<int>(index)));
    markDirty(QSGNode::DirtyMaterial);
  }

 private:
  QList<QSGTexture *> textures_;
  std::vector<GLuint> ids_;
};

// Blocks until the draws issued so far are done.  Called while syncing, so that
// covers the previous frame, which sampled the buffer about to be released.
void waitForDraws() {
  QOpenGLContext *context = QOpenGLContext::currentContext();
  if (!context) return;
  QOpenGLExtraFunctions *gl = context->extraFunctions();
  if (const GLsync done = gl->glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0)) {
    gl->glClientWaitSync(done, GL_SYNC_FLUSH_COMMANDS_BIT, 100000000);
    gl->glDeleteSync(done);
  }
}

void closeRing(std::vector<dmabuf::Buffer> *ring) {
  dmabuf::closeFds(*ring);
  delete ring;
}

}  // namespace

DmabufFrameItem::DmabufFrameItem(QQuickItem *parent) : QQuickItem(parent) {
  setFlag(ItemHasContents, true);
  retry_.setInterval(1000);
  connect(&retry_, &QTimer::timeout, this, &DmabufFrameItem::connectToProducer);
}

DmabufFrameItem::~DmabufFrameItem() {
  notifier_.reset();
  if (socket_ >= 0) ::close(socket_);
  dmabuf::closeFds(partial_);
}

void DmabufFrameItem::setOutput(const QString &output) {
  if (output_ == output) return;
  output_ = output;
  emit outputChanged();
  disconnectFromProducer();
  connectToProducer();
}

void DmabufFrameItem::setSourceRect(const QRectF &rect) {
  if (sourceRect_ == rect) return;
  sourceRect_ = rect;
  emit sourceRectChanged();
  update();
}

void DmabufFrameItem::setFillMode(const QString &mode) {
  if (fillMode_ == mode) return;
  fillMode_ = mode;
  emit fillModeChanged();
  update();
}

void DmabufFrameItem::geometryChange(const QRectF &newGeometry, const QRectF &oldGeometry) {
  QQuickItem::geometryChange(newGeometry, oldGeometry);
  update();
}

void DmabufFrameItem::connectToProducer() {
  if (output_.isEmpty() || socket_ >= 0 || failed_) return;
  socket_ = dmabuf::connectTo(
      dmabuf::socketPath(sanitizeBridgeOutput(output_).toStdString()));
  if (socket_ < 0) {
    // No relay (video wallpaper, older daemon, daemon down): probe slowly.
    retry_.start();
    return;
  }
  retry_.stop();
  // This view samples the buffers, so nobody has to read frames back for it.
  dmabuf::signal(socket_, dmabuf::kNeedCpu, 0);
  notifier_ = std::make_unique<QSocketNotifier>(socket_, QSocketNotifier::Read);
  connect(notifier_.get(), &QSocketNotifier::activated, this, &DmabufFrameItem::readSocket);
}

void DmabufFrameItem::disconnectFromProducer() {
  if (notifier_) {
    notifier_->setEnabled(false);
    notifier_.release()->deleteLater();
  }
  if (socket_ >= 0) ::close(socket_);
  socket_ = -1;
  dmabuf::closeFds(partial_);
  failed_ = false;
  drop();
}

void DmabufFrameItem::drop() {
  next_.reset();
  ring_.reset();
  pending_ = {};
  shown_ = {};
  setActive(false);
  update();
}

void DmabufFrameItem::readSocket() {
  dmabuf::Buffer message;
  int state = 0;
  while (socket_ >= 0 && (state = dmabuf::receive(socket_, message)) == 1) {
    const dmabuf::Message &info = message.info;
    if (failed_) {
      dmabuf::closeFds(message);
      continue;
    }
    if (info.type == dmabuf::kBuffer) {
      if (dmabuf::collect(partial_, message)) {
        next_ = std::shared_ptr<Ring>(new Ring(std::move(partial_)), closeRing);
        partial_.clear();
      }
      continue;
    }
    dmabuf::closeFds(message);
    if (info.type == dmabuf::kFrame) {
      // The old picture stays up until the first frame of a new buffer set.
      if (next_ && next_->front().info.generation == info.generation) {
        ring_ = std::move(next_);
        pending_ = {};
        shown_ = {};
        const int width = static_cast<int>(ring_->front().info.width);
        const int height = static_cast<int>(ring_->front().info.height);
        if (width != width_ || height != height_) {
          width_ = width;
          height_ = height;
          emit frameSizeChanged();
        }
      }
      if (!ring_ || ring_->front().info.generation != info.generation ||
          info.index >= ring_->size()) {
        continue;
      }
      // A frame that was never drawn is free again right away.
      if (pending_.valid && pending_.index != info.index) reply(dmabuf::kRelease, pending_);
      pending_ = {true, info.generation, info.index};
      update();
    } else if (info.type == dmabuf::kEnd) {
      drop();
    }
  }
  if (state < 0) {
    // The daemon went away.  Hand the screen back to the SHM image.
    disconnectFromProducer();
    retry_.start();
  }
}

void DmabufFrameItem::reply(uint32_t type, const Frame &frame) {
  if (socket_ < 0) return;
  dmabuf::signal(socket_, static_cast<dmabuf::Type>(type), frame.index, frame.generation);
}

void DmabufFrameItem::setActive(bool active) {
  if (active_ == active) return;
  active_ = active;
  emit activeChanged();
}

void DmabufFrameItem::fail() {
  qWarning("anispaper: zero-copy path unavailable, using shared memory");
  // Stay connected: it is how the daemon knows to keep producing CPU frames.
  reply(dmabuf::kFailed, {});
  failed_ = true;
  drop();
}

QSGNode *DmabufFrameItem::updatePaintNode(QSGNode *oldNode, UpdatePaintNodeData *) {
  auto *node = static_cast<RingNode *>(oldNode);
  if (!ring_ || (!pending_.valid && !shown_.valid)) {
    delete node;
    return nullptr;
  }
  if (!node || node->source != ring_) {
    const bool openGl =
        window()->rendererInterface()->graphicsApi() == QSGRendererInterface::OpenGL;
    if (!node) node = new RingNode;
    if (!openGl || !node->import(*ring_, window())) {
      delete node;
      QMetaObject::invokeMethod(this, [this] { fail(); }, Qt::QueuedConnection);
      return nullptr;
    }
    node->source = ring_;
  }

  if (pending_.valid) {
    if (shown_.valid && shown_.index != pending_.index) {
      waitForDraws();
      reply(dmabuf::kRelease, shown_);
    }
    shown_ = pending_;
    pending_ = {};
    if (!active_) {
      QMetaObject::invokeMethod(this, [this] { setActive(ring_ != nullptr); },
                                Qt::QueuedConnection);
    }
  }
  node->show(shown_.index);
  const anispaper::FramePlacement placement = anispaper::placeFrame(
      QSizeF(width_, height_), sourceRect_, size(), fillMode_);
  node->setRect(placement.target);
  node->setSourceRect(placement.source);
  node->setFiltering(QSGTexture::Linear);
  return node;
}
