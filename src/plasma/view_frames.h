#pragma once

// Which buffers one view of a zero-copy stream holds.  Shared with the test.

#include <cstdint>

struct ViewFrames {
  struct Frame {
    bool valid = false;
    uint32_t generation = 0;
    uint32_t index = 0;
  };

  Frame pending;  // newest frame, not drawn yet
  Frame shown;    // last frame drawn

  // A newer frame arrived; `release(frame)` hands a buffer back.
  template <class Release>
  void receive(const Frame &next, Release release) {
    if (pending.valid && pending.index != next.index) {
      release(pending);
      // The view is not drawing (hidden, screen off, locked) or draws slower
      // than the producer.  Keep only the newest frame: two stopped views that
      // each kept a drawn one too would pin the whole ring.  No fence needed,
      // that draw is more than a producer frame old.
      if (shown.valid) release(shown);
      shown = {};
    }
    pending = next;
  }

  // The view is about to draw `pending`.
  template <class Release>
  void draw(Release release) {
    if (!pending.valid) return;
    if (shown.valid && shown.index != pending.index) release(shown);
    shown = pending;
    pending = {};
  }
};
