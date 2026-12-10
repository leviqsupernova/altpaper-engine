#pragma once

#include <array>
#include <memory>

// What Wallpaper Engine hands a page's audio listener: 64 left then 64 right
// frequency bands of the system's output, low to high, 0..1.  An instance holds
// a record stream on the default sink's monitor (nothing is ever played);
// destroying it ends the capture.
class AudioSpectrum {
 public:
  using Bands = std::array<float, 128>;

  AudioSpectrum();
  ~AudioSpectrum();

  // Call about 30 times a second.  Silence while there is nothing to hear.
  const Bands &update();

 private:
  struct Capture;
  std::unique_ptr<Capture> capture_;
  Bands bands_{};
};
