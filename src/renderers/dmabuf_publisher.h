#pragma once

// Child side of the zero-copy channel for the video and web renderers: the
// scene engine's buffer ring and server (src/scene_engine/dmabuf_export.h,
// src/bridge/dmabuf_channel.h), driven from the Qt event loop.  Every call
// except cpuNeeded() needs the same EGL context current.

#include <functional>
#include <memory>

class DmabufPublisher final {
 public:
  // A consumer asked for one CPU frame.  Called from the event loop, never
  // from inside another call.
  std::function<void()> onSnapshot;

  DmabufPublisher();
  ~DmabufPublisher();

  // False when the context cannot export buffers: the caller stays on shared
  // memory.  ANISPAPER_NO_DMABUF=1 forces that.
  bool start(int width, int height);
  void stop();
  bool active() const;

  // Framebuffer of a free buffer for the next picture, 0 when all are held.
  // The top row of the picture goes to GL row 0.
  unsigned int beginFrame();
  // Announces that picture once the GPU has finished it.
  void endFrame();
  // False when every consumer imports the buffers.
  bool cpuNeeded() const;
  // Framebuffer of the newest published picture, 0 before the first.
  unsigned int latestFramebuffer() const;
  // Draws the newest picture into `fbo` upside down, i.e. in GL's row order.
  void blitLatestFlipped(unsigned int fbo);

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};
