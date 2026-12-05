/*
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#include "watermark.h"

#include <algorithm>
#include <cctype>

#include "watermark_font.h"

namespace crossdesk::watermark {
namespace {

bool Inside(const Canvas& canvas, int x, int y) {
  return x >= 0 && y >= 0 && x < canvas.width && y < canvas.height;
}

void Lighten(unsigned char* pixel, int alpha) {
  *pixel = static_cast<unsigned char>(*pixel + ((255 - *pixel) * alpha) / 255);
}

void Darken(unsigned char* pixel, int alpha) {
  *pixel = static_cast<unsigned char>(*pixel - (*pixel * alpha) / 255);
}

const unsigned char* GlyphRows(char character) {
  const int code = static_cast<unsigned char>(character);
  // 非 ASCII（例如中文邮箱别名）统一画成 '?'，不静默丢字。
  const int clamped =
      (code < kFirstChar || code > kLastChar) ? '?' : code;
  return kGlyphs[clamped - kFirstChar];
}

}  // namespace

int ScaleForHeight(int height) {
  if (height <= 0) return 2;
  return std::clamp(height / 360, 2, 6);
}

int TileRowSpacing(int height) { return std::max(48, height / 5); }

int TextWidthPixels(const std::string& text, int scale) {
  return static_cast<int>(text.size()) * kGlyphWidth * std::max(1, scale);
}

int DrawGlyph(const Canvas& canvas, char character, int origin_x, int origin_y,
              int scale, int alpha) {
  if (!canvas.luma || canvas.stride < canvas.width || canvas.width <= 0 ||
      canvas.height <= 0) {
    return 0;
  }
  const int step = std::max(1, scale);
  const int clamped_alpha = std::clamp(alpha, 0, 255);
  if (clamped_alpha == 0) return 0;
  const unsigned char* rows = GlyphRows(character);
  int drawn = 0;
  // 先画 1 倍投影再画正文，避免后画的投影盖掉先画的正文。
  for (const int pass : {0, 1}) {
    const int offset = pass == 0 ? step : 0;
    for (int row = 0; row < kGlyphHeight; ++row) {
      const unsigned char bits = rows[row];
      if (bits == 0) continue;
      for (int column = 0; column < kGlyphWidth; ++column) {
        if ((bits & (1u << column)) == 0) continue;
        for (int dy = 0; dy < step; ++dy) {
          for (int dx = 0; dx < step; ++dx) {
            const int x = origin_x + column * step + dx + offset;
            const int y = origin_y + row * step + dy + offset;
            if (!Inside(canvas, x, y)) continue;
            unsigned char* pixel = canvas.luma + y * canvas.stride + x;
            if (pass == 0) {
              Darken(pixel, clamped_alpha);
            } else {
              Lighten(pixel, clamped_alpha);
            }
            ++drawn;
          }
        }
      }
    }
  }
  return drawn;
}

int DrawText(const Canvas& canvas, const std::string& text, int origin_x,
             int origin_y, int scale, int alpha) {
  const int advance = kGlyphWidth * std::max(1, scale);
  int drawn = 0;
  for (size_t index = 0; index < text.size(); ++index) {
    drawn += DrawGlyph(canvas, text[index], origin_x + static_cast<int>(index) * advance,
                       origin_y, scale, alpha);
  }
  return drawn;
}

int Apply(const Canvas& canvas, const std::string& text, int opacity_percent) {
  if (!canvas.luma || canvas.width <= 0 || canvas.height <= 0 ||
      canvas.stride < canvas.width || text.empty()) {
    return 0;
  }
  const int alpha = std::clamp(opacity_percent, 0, 100) * 255 / 100;
  if (alpha == 0) return 0;

  const int scale = ScaleForHeight(canvas.height);
  const int glyph_width = TextWidthPixels(text, scale);
  if (glyph_width <= 0) return 0;
  // 平铺：横向按整段文字宽度留一个间隔，纵向隔行错开半个周期，
  // 既覆盖画面又能挡住局部裁剪。
  const int column = glyph_width + 12 * scale;
  const int row = TileRowSpacing(canvas.height);
  int drawn = 0;
  int band = 0;
  for (int y = row / 3; y < canvas.height; y += row, ++band) {
    const int offset = (band % 2 == 0) ? 0 : column / 2;
    for (int x = -column + offset; x < canvas.width; x += column) {
      drawn += DrawText(canvas, text, x, y, scale, alpha);
    }
  }
  return drawn;
}

}  // namespace crossdesk::watermark
