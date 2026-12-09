#pragma once

// Size of the picture a scene renderer produces.  Plain C++: the scene engine
// child has no Qt.

#include <algorithm>
#include <cmath>

namespace anispaper {

// Largest buffer on any side, and in total (two 4K screens side by side).
constexpr int kMaxPictureSide = 7680;
constexpr double kMaxPicturePixels = 7680.0 * 2160.0;

struct PictureSize {
  int width = 0;
  int height = 0;
};

// The whole picture, never cropped.  It is shrunk (never enlarged) to what is
// needed to cover coverW x coverH; 0x0 keeps its own size ("centre").
inline PictureSize pictureSize(int width, int height, int coverW, int coverH) {
  if (width <= 0 || height <= 0) return {};
  double scale = 1.0;
  if (coverW > 0 && coverH > 0) {
    scale = std::min(1.0, std::max(static_cast<double>(coverW) / width,
                                   static_cast<double>(coverH) / height));
  }
  scale = std::min(scale, static_cast<double>(kMaxPictureSide) / std::max(width, height));
  scale = std::min(scale, std::sqrt(kMaxPicturePixels / (static_cast<double>(width) * height)));
  return {std::max(1, static_cast<int>(std::lround(width * scale))),
          std::max(1, static_cast<int>(std::lround(height * scale)))};
}

}  // namespace anispaper
