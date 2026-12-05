/*
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _WATERMARK_H_
#define _WATERMARK_H_

#include <string>

namespace crossdesk::watermark {

// NV12 的亮度面（Y 平面）。色度面不动：半透明灰字只改亮度，人眼几乎看不出
// 颜色偏移，却能省掉一次全色度遍历。
struct Canvas {
  unsigned char* luma = nullptr;
  int width = 0;
  int height = 0;
  int stride = 0;
};

// 把 text（ASCII）以半透明、平铺、交错偏移的方式叠加到画面上。
// 返回实际绘制的字形数量；画布无效或文本为空时返回 0。
int Apply(const Canvas& canvas, const std::string& text, int opacity_percent);

// 单个字形绘制（测试用）。返回实际写入的像素数。
int DrawGlyph(const Canvas& canvas, char character, int origin_x, int origin_y,
              int scale, int alpha);

// 连续绘制一段文本（带 1 像素投影，保证黑白背景下都可读）。
int DrawText(const Canvas& canvas, const std::string& text, int origin_x,
             int origin_y, int scale, int alpha);

// 按画面高度选择字号：1080p 约 3 倍，4K 约 6 倍，下限 2 倍保证小窗口也可读。
int ScaleForHeight(int height);

// 平铺行距，以及一段文本按给定倍率渲染后的宽度。
int TileRowSpacing(int height);
int TextWidthPixels(const std::string& text, int scale);

}  // namespace crossdesk::watermark

#endif
