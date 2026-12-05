#include <cstdint>
#include <iostream>
#include <string>
#include <vector>

#include "watermark.h"

namespace {

int failures = 0;

bool Expect(bool condition, const char* message) {
  if (condition) return true;
  std::cerr << "FAIL: " << message << '\n';
  ++failures;
  return false;
}

struct Fixture {
  int width;
  int height;
  std::vector<unsigned char> data;
  crossdesk::watermark::Canvas canvas;
  static constexpr int kCanary = 16;

  Fixture(int w, int h, unsigned char value = 128)
      : width(w),
        height(h),
        data(static_cast<size_t>(w) * h + kCanary, 0xA5) {
    std::fill(data.begin(), data.begin() + static_cast<size_t>(w) * h, value);
    canvas.luma = data.data();
    canvas.width = w;
    canvas.height = h;
    canvas.stride = w;
  }

  bool CanaryIntact() const {
    for (size_t i = static_cast<size_t>(width) * height; i < data.size(); ++i) {
      if (data[i] != 0xA5) return false;
    }
    return true;
  }

  size_t ChangedPixels(unsigned char original) const {
    size_t changed = 0;
    for (size_t i = 0; i < static_cast<size_t>(width) * height; ++i) {
      if (data[i] != original) ++changed;
    }
    return changed;
  }
};

}  // namespace

int main() {
  using namespace crossdesk::watermark;

  // 正常叠加：画面被改动，且绝不写到画布之外。
  {
    Fixture fixture(320, 180);
    const int drawn = Apply(fixture.canvas, "user@example.com 2026-12-05 03:20", 30);
    Expect(drawn > 0, "watermark should draw glyphs");
    Expect(fixture.ChangedPixels(128) > 0, "watermark should change pixels");
    Expect(fixture.CanaryIntact(), "watermark must stay inside the luma plane");
  }

  // 透明度 0 / 空文本 / 空画布：一个像素都不该动。
  {
    Fixture fixture(64, 64);
    Expect(Apply(fixture.canvas, "a", 0) == 0, "zero opacity must draw nothing");
    Expect(fixture.ChangedPixels(128) == 0, "zero opacity must not change pixels");
    Expect(Apply(fixture.canvas, "", 50) == 0, "empty text must draw nothing");
    Canvas empty;
    Expect(Apply(empty, "a", 50) == 0, "null canvas must be rejected");
  }

  // 字号随分辨率缩放，且有上下限。
  Expect(ScaleForHeight(1080) == 3, "1080p should use scale 3");
  Expect(ScaleForHeight(2160) == 6, "4K should use scale 6");
  Expect(ScaleForHeight(100) == 2, "tiny frames should clamp to scale 2");

  // 文本宽度按字宽 * 字符数 * 倍率计算。
  Expect(TextWidthPixels("abc", 2) == 3 * 8 * 2, "text width should match glyph advance");

  // 单字形：像素落点正确且带投影，非 ASCII 退化成 '?'。
  {
    Fixture fixture(64, 32, 200);
    const int drawn = DrawGlyph(fixture.canvas, 'A', 4, 4, 2, 255);
    Expect(drawn > 0, "glyph A should draw pixels");
    Expect(fixture.CanaryIntact(), "glyph must stay inside the canvas");
    const int unknown = DrawGlyph(fixture.canvas, static_cast<char>(0xC3), 40, 4, 2, 255);
    Expect(unknown > 0, "non-ASCII characters must fall back to a visible glyph");
  }

  // 平铺覆盖：同一帧上至少出现在多个纵向区间，避免被裁掉一角就看不见。
  {
    Fixture fixture(640, 360, 0);
    Apply(fixture.canvas, "6glive 2026-12-05", 40);
    const int row = TileRowSpacing(360);
    std::vector<int> bands(static_cast<size_t>(360 / row + 1), 0);
    for (int y = 0; y < 360; ++y) {
      for (int x = 0; x < 640; ++x) {
        if (fixture.data[static_cast<size_t>(y) * 640 + x] > 0) {
          bands[static_cast<size_t>(y / row)] = 1;
          break;
        }
      }
    }
    int lit_bands = 0;
    for (const int hit : bands) lit_bands += hit;
    Expect(lit_bands >= 3, "watermark should tile across several rows");
  }

  if (failures != 0) {
    std::cerr << failures << " check(s) failed\n";
    return 1;
  }
  std::cout << "watermark_test: all checks passed\n";
  return 0;
}
