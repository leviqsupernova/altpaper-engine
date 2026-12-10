// Wallpaper property colours are 0..1 even when written without decimals.
#include "WallpaperEngine/Data/Builders/ColorBuilder.h"

#include <cstdio>

int main() {
  using WallpaperEngine::Data::Builders::ColorBuilder;
  const auto red = ColorBuilder::parse("1 0 0");
  const auto white = ColorBuilder::parse("1 1 1");
  const auto eightBit = ColorBuilder::parse("255 0 0");
  const auto decimal = ColorBuilder::parse("0.5 0 0");
  const bool ok = red.r == 1.0f && red.g == 0.0f && red.a == 1.0f && white.b == 1.0f &&
                  eightBit.r == 1.0f && decimal.r == 0.5f;
  if (!ok) std::fprintf(stderr, "color_builder: FAIL red=%f white=%f\n", red.r, white.b);
  return ok ? 0 : 1;
}
