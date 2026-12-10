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

  // A newer frame arrived; `release(frame)` hands a buffer back.  True when
  // it is the first one since the last draw: call idle() if it stays undrawn.
  template <class Release>
  bool receive(const Frame &next, Release release) {
    const bool first = !pending.valid;
    if (!first && pending.index != next.index) release(pending);
    pending = next;
    return first;
  }

  // `pending` stayed undrawn for kIdleMs: the view is hidden, its screen off
  // or locked.  It gives the drawn buffer back too, or two such views would pin
  // the whole ring.  No fence needed: that draw is at least kIdleMs old, which
  // is also where the fenced path gives up waiting.
  template <class Release>
  void idle(Release release) {
    if (!pending.valid || !shown.valid) return;
    release(shown);
    shown = {};
  }

  static constexpr int kIdleMs = 100;

  // The view is about to draw `pending`.
  template <class Release>
  void draw(Release release) {
    if (!pending.valid) return;
    if (shown.valid && shown.index != pending.index) release(shown);
    shown = pending;
    pending = {};
  }
};
